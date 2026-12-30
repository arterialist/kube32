# Cluster links and redundant control planes

The cluster link carries kubelet API connections, reverse node proxy connections,
and control-plane quorum replication over encrypted datagrams. Standard Kube32
clusters still use HTTP or HTTPS over IP by default, and a single
[board hotspot](../quickstart.md#run-on-boards-alone) remains the simplest
deployment when every device shares an IP subnet.

| Mode | Wire carrier | Worker requirement |
| --- | --- | --- |
| Default | HTTP or HTTPS over TCP | IP route to the API server |
| Link over UDP | Encrypted datagrams up to 1400 bytes | Reachable voter IPv4 UDP endpoints |
| Link over ESP-NOW | Encrypted radio frames up to 250 bytes | Wi-Fi radio on the same channel, without SSID or DHCP |

## Architecture

### Stream proxy and reverse node connections

Every linked worker binds a local TCP proxy on `127.0.0.1:6443`, and every
redundant voting control plane binds a local proxy on `127.0.0.1:16443`. When the
local kubelet or serial console relay connects to that loopback port, the link
runtime discovers which voter is currently serving, opens a reliable stream over
UDP or ESP-NOW, and splices the byte stream into the leader's local API port.
HTTP methods, JSON payloads, bearer tokens, watches, and TLS handshakes pass
through unchanged.

Workers also send periodic presence beacons carrying their node name and local pod
HTTP server port. When the active leader handles a node proxy request, reads
container logs, or fetches a pod checkpoint from a linked worker, the leader binds
an ephemeral local listener and opens a reverse stream back to that worker's pod
server. Management endpoints therefore work even on radio-only workers that hold
no IPv4 address.

The link does not create a general IP overlay for arbitrary pod sockets, external
internet downloads, or network time on radio-only workers. Disconnected nodes
should run embedded WebAssembly images. Operators can administer a radio-only
cluster through the [USB serial gateway](../cluster-access.md) attached to any
voting board, whether that board is currently leading or in standby. The
[pod event channel](espnow-ipc.md) continues to run independently.

### Standby voters and in-process failover

Only boards with PSRAM and writable storage participate as voters. Every voting
board starts its local pod HTTP server, kubelet, console task, and USB serial
relay at boot, regardless of leadership state. A standby voter registers its own
node with the active leader through the local link proxy, remains available to
run scheduled pods, and forwards port 6443 requests arriving over its USB serial
console to whichever voter leads.

Leadership transitions happen in-process. When a standby board wins an election,
it recovers the latest replicated registry state and starts the API server,
scheduler, controllers, and ingress without rebooting. When a leader loses its
majority lease or observes a higher ballot, it stops those control-plane services
in-process and returns to standby while its local kubelet and running pods
continue uninterrupted. The host simulator follows the same in-process promotion
and step-down lifecycle.

### Shared TLS identity

When TLS is enabled on a redundant control plane configured with a voter key, the
first elected leader generates the cluster ECDSA P-256 keypair and self-signed
certificate, then stores them in `/_cluster/tls_key` and `/_cluster/tls_crt`
encrypted with AES-256-GCM under a subkey derived from the voter key. Any
subsequent leader unseals and serves the same certificate, preserving client and
worker TLS trust across failovers. Workers hold only the transport link key and
cannot decrypt voter-sealed secrets.

## Configuring boards

The static roster lists only the voting control planes, ordered from `1` to the
voter count. Workers join and leave dynamically without appearing in the voter
roster, so adding or replacing workers never invalidates voter storage or hits NVS
length limits.

Assign roles explicitly before configuring the link. Generate a 32-byte link key
in hexadecimal with `openssl rand -hex 32` and install it on every participating
node. For redundant voters, generate a second, independent 32-byte voter key and
install it only on the voting control planes. Provision keys over private local
consoles and never commit them to source control.

### ESP-NOW links

For a single radio control plane on channel 6, read the board's station MAC from
`K32_CMD:STATUS`, strip the colons, and list that one voter:

```text
K32_CMD:ROLE:control-plane
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:LINK:1,1,now:6,020000000001
```

Any number of radio workers on channel 6 join dynamically without listing MAC
addresses:

```text
K32_CMD:ROLE:worker
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:LINK:now:6
```

Workers also accept `K32_CMD:LINK:worker,now:6` or an optional explicit voter MAC
list `K32_CMD:LINK:worker,now:6,020000000001,...` to restrict discovery to
specific voters on a shared channel. Radio-only mode skips Wi-Fi association even
when station credentials are stored in NVS.

For a three-voter redundant control plane on channel 6, list the three voter
station MACs in the same order on voters `1`, `2`, and `3`:

```text
K32_CMD:ROLE:control-plane
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:VOTEKEY:<different-64-hex-voter-key>
K32_CMD:LINK:1,3,now:6,020000000001,020000000002,020000000003
```

### UDP links

Over an IP network that permits peer UDP traffic, list the ordered voter
`ip:port` endpoints on each voter:

```text
K32_CMD:ROLE:control-plane
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:VOTEKEY:<different-64-hex-voter-key>
K32_CMD:LINK:1,3,udp,192.168.1.10:7500,192.168.1.11:7500,192.168.1.12:7500
```

Dynamic UDP workers point to the same voter list and bind an ephemeral local UDP
port automatically:

```text
K32_CMD:ROLE:worker
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:LINK:worker,udp,192.168.1.10:7500,192.168.1.11:7500,192.168.1.12:7500
```

### Disconnecting and key rotation

Send `K32_CMD:LINK:off` to disable the link and reboot back into standard
networking and the local store journal. `K32_CMD:LINKKEY:off` and
`K32_CMD:VOTEKEY:off` erase the stored keys. Reboot after rotating keys.

## Quorum and delta replication

### Pre-Vote and leader leases

A single voter starts serving immediately without running elections. Redundant
clusters should use an odd voter count such as three or five so a majority of
`floor(V / 2) + 1` voters can elect a leader and commit writes despite one or two
offline boards.

Before starting a real ballot, a candidate runs a Pre-Vote round that neither
increments its persisted promise nor forces other voters to step down. Voters
reject Pre-Vote requests while they hold an active follower lease from a healthy
leader. A rebooting standby board or a voter behind an asymmetric link drop
therefore cannot disrupt an established leader.

Once a candidate gathers a Pre-Vote majority, it persists a higher ballot,
collects accepted state summaries from a majority, fetches the newest registry
image if another voter holds a newer revision, and synchronizes that baseline to
a majority before opening the API server.

### Incremental delta replication and flash persistence

During normal operation, the leader replicates each store mutation as a compact,
SHA-256-verified delta record from a 256-entry ring buffer rather than sending
full registry snapshots. Full chunked snapshot transfers occur only during initial
promotion or when a lagging voter falls behind the leader's delta history. The
[object store](radix-store.md) releases its read lock before awaiting quorum
acknowledgment, keeping concurrent API reads responsive while writes replicate.

Each voter stores its ballot metadata and durable objects in `quorum/k32.vote`
using `FlashLog`, routed through the dedicated internal-RAM storage task on ESP32.
Voter persistence follows the store's persistence classes:

- Ephemeral objects such as `Lease` renewals and `Event` records replicate in RAM
  across the quorum without writing to flash, bounded by a 32 KiB LRU budget.
- Deferred status updates such as routine `Node` heartbeats skip flash writes
  while their durable fields are unchanged, coalescing periodic flash checkpoints
  to five-minute intervals.
- Durable registry mutations append incremental `Put` or `Delete` records and
  sync `FlashLog` on a majority before the API server returns success. Revision
  numbers are reserved ahead in steps of 256 so `resourceVersion` stays monotonic
  across failovers without extra metadata writes on ephemeral updates.

### Operational boundaries

Voter membership is fixed for a given `k32.vote` file. Changing the voter count or
voter order requires starting with a fresh quorum directory. Do not clone voter
IDs or wipe an individual voter's file to rejoin an active quorum.

Durable replicated registry capacity is bounded to 128 KiB. Node-local blobs,
firmware slots, local volumes, wall clocks, and live WebAssembly linear memory do
not replicate. Reads are served from the lease-holding leader's local store
without a cross-quorum read barrier, so a partitioned leader can serve stale
reads briefly until its lease expires and it steps down. Keep API authentication
enabled on untrusted networks because possession of the transport link key admits
a node to the datagram carrier.

## Wire protocol

`cluster::Driver` sends and receives datagrams up to 250 bytes on ESP-NOW and up
to 1400 bytes on UDP. Zero-PSRAM UDP workers cap outbound datagrams at 576 bytes
to keep socket and reassembly buffers small in internal SRAM.

### Packet header

Every packet uses version 2 of the `KL` envelope, with 24 bytes of authenticated
associated data and a 16-byte AES-256-GCM tag:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 2 | Magic `KL` |
| 2 | 1 | Protocol version `2` |
| 3 | 1 | Traffic class: `0` for discovery and streams, `1` for voter consensus |
| 4 | 4 | Source node ID, little-endian `u32` |
| 8 | 4 | Destination node ID, little-endian `u32`, or `0` for voter broadcast |
| 12 | 6 | Sender random per-boot salt, first 48 bits of the 96-bit GCM IV |
| 18 | 6 | Sender monotonic packet sequence, low 48 bits of the 96-bit GCM IV |
| 24 | n | AES-256-GCM ciphertext |
| 24 + n | 16 | AES-256-GCM authentication tag |

Each sender derives a per-boot subkey as `SHA-256(master_key || "KL2-SUBKEY" ||
class || src_id || boot_salt)`, using the link key for class `0` and the voter key
for class `1`. Deterministic packet counters therefore never reuse a key-and-nonce
pair across nodes or reboots. Receivers maintain a 64-packet sliding replay
window per peer and permanently retire superseded boot salts. Class `1` consensus
traffic additionally requires a live `v` / `w` challenge-response exchange before
accepting a new peer boot salt.

### Stream and discovery messages

Class `0` payloads begin with a one-byte frame type:

| Type | Direction | Purpose |
| --- | --- | --- |
| `D` | Client to voters | Probe for the active leader with an 8-byte nonce |
| `L` | Leader to client | Announce serving ballot and a time-bucketed stateless cookie |
| `W` | Worker to leader | Register worker node name and local pod server port |
| `N` | Leader to worker | Wake the worker kubelet for an immediate pod sync |
| `O` | Client to leader | Open a forward API stream using the leader's stateless cookie |
| `o` | Leader to worker | Open a reverse stream to the worker's advertised pod server port |
| `C` | Acceptor to initiator | Confirm stream establishment and assign the random 8-byte stream cookie |
| `B` | Either direction | Carry sequenced stream payload bytes and optional `FIN` flag |
| `K` | Either direction | Acknowledge cumulative receive sequence, 8-segment `SACK` mask, and window state |
| `P` | Either direction | Probe an idle established stream such as a long-lived watch |
| `R` | Either direction | Reset and tear down an unknown or aborted stream |

Each stream allows up to eight unacknowledged segments in flight on PSRAM boards
and hosts, or two segments on boards without PSRAM. Unacknowledged segments not
covered by the peer's selective acknowledgment bitmask retransmit after 80 ms.
Unestablished streams expire after 2.5 seconds so unreachable leaders or key
mismatches cannot accumulate queued socket buffers on constrained workers.

### Consensus messages

Class `1` payloads carry an eight-byte little-endian ballot after a one-byte
message type:

| Type | Purpose |
| --- | --- |
| `Q`, `R` | Pre-Vote request and grant |
| `P`, `V` | Prepare request and promise carrying live, durable, and reserved revisions |
| `F`, `D` | Candidate fetch request and chunked snapshot transfer from the newest voter |
| `A`, `Y` | Leader snapshot proposal or catch-up chunk and follower progress acknowledgment |
| `H` | Periodic leader heartbeat carrying current committed revision and lease round |
| `E`, `e`, `p` | Incremental delta chunk, full delta acknowledgment, and multi-chunk progress |
| `m` | Follower notice requesting missing revisions from its current accepted point |
| `N` | Higher-ballot rejection |

## Verification

On a host built with OpenSSL 3, set `K32_LINK` to the string following
`K32_CMD:LINK:`, `K32_LINK_KEY` to the 64-character hex link key, and
`K32_VOTE_KEY` to a distinct 64-character hex voter key on redundant voters. Use
separate `--data-dir`, `--port`, `--ipc-port`, and `--node-name` values per
process. Host workers bind their local proxy on port `16443`, overridable with
`K32_PROXY_PORT`. Omit `--enable-flash` on replicated voters so `k32.vote` owns
persistence.

```sh
ctest --test-dir build -R 'test_quorum|test_cluster_failover' --output-on-failure
VOTERS=1 python3 tools/tests/cluster_failover.py
VOTERS=3 python3 tools/tests/cluster_failover.py
VOTERS=5 python3 tools/tests/cluster_failover.py
```

### Hardware verification

Physical testing verified the protocol across a RISC-V ESP32-S31 CoreBoard with
16 MiB PSRAM and an Xtensa AtomS3 Lite with no PSRAM:

- Over radio-only ESP-NOW on channel 6, the AtomS3 Lite joined dynamically with
  `K32_CMD:LINK:now:6` while omitted from the control-plane roster. With a
  mismatched link key, the worker remained excluded and held stable internal heap
  headroom without exhausting IPC diagnostic memory. With matching keys, both
  nodes reported `Ready`, reverse node proxy queries and live pod log streams
  succeeded over ESP-NOW, a running `wasm://embedded/echo` pod survived a leader
  reset, and pod deletion after leader recovery reclaimed the full worker pod
  pool.
- In combined access-point and station mode with an unreachable upstream SSID on
  the control plane, exponential station scan backoff kept the local
  `Kube32-Cluster` hotspot stable across repeated pod create, log, and delete
  cycles on both boards without heartbeat stack overflows or stuck terminating
  pods.
- In a four-node UDP cluster combining the physical ESP32-S31 voter, two host
  simulator voters, and the zero-PSRAM AtomS3 Lite as a dynamic UDP worker, the
  physical ESP32-S31 elected itself leader, committed ConfigMap and Pod mutations
  through the delta flash log without rebooting, and served reverse node proxy
  and container log streams from the AtomS3 Lite. Rebooting the physical leader
  triggered failover to a host voter presenting the same voter-sealed TLS
  certificate and preserving object UIDs and resourceVersions. When the physical
  board rejoined in standby, Pre-Vote left the active leader undisturbed, the USB
  serial gateway forwarded API requests through the standby board to the active
  leader, and stopping the host leader promoted the standby ESP32-S31 back to
  active HTTPS leader in-process without a reboot.
