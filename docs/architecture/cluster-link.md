# Cluster links and redundant control planes

This experimental mode carries kubelet API connections and control-plane
replication over datagrams. Ordinary kube32 still uses HTTP or HTTPS over
IP by default. A single [board hotspot](../quickstart.md#run-on-boards-alone)
is the simplest choice when every device needs IP connectivity.

| Choice | What crosses the network | What a worker needs |
| --- | --- | --- |
| Default | HTTP or HTTPS | An IP route to the API |
| Link over UDP | Encrypted binary datagrams | Stable IPv4 addresses and reachable UDP ports |
| Link over ESP-NOW | Encrypted binary radio frames | A supported Wi-Fi radio on the same channel, with no SSID or DHCP |

The worker connects to a local proxy. For each new connection the proxy asks
the configured voters which one is serving. The leader connects to its own
API locally and the proxies transfer the stream in both directions. Existing
HTTP methods, JSON, bearer credentials and TLS stay intact. Loopback sockets
are required locally. No IP packets need to cross the radio in ESP-NOW mode.
The ordinary pod event channel remains independent.

There is no IP overlay for pod traffic. Direct HTTP to another node, external
downloads, network time, remote device calls and IP-based ingress need
separate connectivity. Use embedded images for disconnected operation.
Manage a radio-only leader over the [USB gateway](../cluster-access.md).
An active watch or request can break during a transfer of leadership.
Clients must reconnect. A client with a fixed address for the old API must
change endpoints or use a worker proxy.

## Configure the boards

Choose a fixed ordered list of endpoints. Number them starting at 1, placing
all voters first and workers after them. Set the role explicitly on each
board, waiting for reboot. Use `K32_CMD:STATUS` for the station MAC. Strip
colons when entering it. Generate a random 32-byte link key, for example
with `openssl rand -hex 32`. For multiple voters generate a second,
independent key and give it only to voters. Use private consoles. Do not
paste actual keys into source files or issue reports.

For a single control plane and one worker on channel 6, replace both example
MACs with the actual station MACs, in the same order on both boards.

```text
K32_CMD:ROLE:control-plane
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:LINK:1,1,now:6,020000000001,020000000002
```

```text
K32_CMD:ROLE:worker
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:LINK:2,1,now:6,020000000001,020000000002
```

The LINK command stores the roster and reboots. Its fields are local ID,
voter count, transport and ordered addresses. Channels 1–11 are accepted.
All nodes must use the same transport and roster. For three voters and two
workers the third voter would use these settings after setting its role.

```text
K32_CMD:LINKKEY:<64-hex-link-key>
K32_CMD:VOTEKEY:<different-64-hex-voter-key>
K32_CMD:LINK:3,3,now:6,020000000001,020000000002,020000000003,020000000004,020000000005
```

The workers in this example use IDs 4 and 5 with voter count 3 and the
same five addresses. For UDP replace the transport and addresses on every
member, for example `udp,192.168.1.10:7500,192.168.1.11:7500` for two nodes.
Reserve the addresses on the router. A hotspot provided by a single voter
would itself be a single point of failure. LOCAL mode controls Wi-Fi
selection independently. Radio-only mode skips association even when
Wi-Fi credentials are saved.

To disconnect the link, send `K32_CMD:LINK:off`. This also works while
waiting for election or after a link startup failure. It returns to the
previous independent store and networking settings. It does not migrate
the quorum data. On an active console, `LINKKEY:off` and `VOTEKEY:off`
with the usual `K32_CMD:` prefix erase the respective stored keys. Restart
to apply a changed key. Protect the stored keys and voter storage as secrets.
A shared link key admits its holders to the transport. Keep API authorization
enabled, and provision compatible trust anchors and credentials for every
possible leader. The link does not replicate private TLS keys.

## Quorum behavior and limits

One voter needs no election. For redundancy use an odd number of PSRAM
boards with writable storage. A group of N voters needs floor(N / 2) + 1
to elect or commit. Three tolerate one unavailable voter, five tolerate two.
Two need both. Workers never vote. A standby waits before starting the API,
controllers and local kubelet, so plan capacity accordingly.

Each voter persists its promised ballot and accepted registry image before
acknowledging. A candidate obtains promises from a majority, adopts the
highest accepted ballot and revision in those replies, and replicates that
image to a majority before starting the API. Each subsequent store mutation
waits for majority acceptance under the store lock. A timed-out write may
have taken effect. Read the object before retrying a non-idempotent request.
An isolated leader can serve stale reads until its timeout. This prototype
does not implement a linearizable read barrier.

On loss of quorum or a higher ballot, an active board restarts. A host
voter exits with code 75 and needs supervision to rejoin. New worker
connections discover the replacement. An individual process or board may
keep executing a workload through a partition. There is no external fence
for physical actuators.

* Membership is static. Never clone an ID, erase a voter's state to rejoin,
  or change the roster or keys on a running quorum. Use a separate fresh
  cluster for membership changes. The board roster string is limited to
  128 bytes. Radio peer tables, airtime, heap and the 12-stream limit also
  bound practical size.
* Use a fresh storage directory. The separate 256 KiB `k32.vote` file uses
  the flash log. Replication transfers complete images up to 48 KiB including
  key and version overhead. Every write incurs flash wear and radio traffic.
  Large clusters or sustained heartbeat traffic can exhaust this budget.
  FAT metadata loss and flash endurance require further qualification.
* Only registry state replicates. Node storage, firmware slots, local volumes,
  external image blobs, live memory, wall clocks and credentials remain local.
  Plan capacity and workload recovery separately. Election does not move a
  running process or provide uninterrupted service.

## Protocol and verification

`cluster::Driver` supplies send and nonblocking receive of datagrams of at
most 250 bytes. Another carrier can implement this interface. MQTT has no
built-in adapter. The six-byte header contains KL, version 1, source,
destination and traffic class. AES-256-GCM authenticates the header and
protects the payload with a fresh 12-byte IV and 16-byte tag. Worker streams
use an open/challenge exchange, directional sequence numbers, acknowledgments,
retries and idle expiry. Voting uses separate keys, ballot numbers, revisions,
rounds and chunk offsets. This assumes trusted participants with shared keys,
not Byzantine consensus.

On a host with OpenSSL 3 set `K32_LINK` to the roster after `K32_CMD:LINK:`,
`K32_LINK_KEY` to the hex link key and `K32_VOTE_KEY` on redundant voters.
Use distinct data directories, API ports and node names. Workers use a local
proxy on 16443, overridable with `K32_PROXY_PORT`. Omit `--enable-flash` for
a replicated store. Run from the repository root after building the simulator.

```sh
ctest --test-dir build -R 'test_quorum|test_cluster_failover' --output-on-failure
VOTERS=1 python3 tools/tests/cluster_failover.py
VOTERS=5 python3 tools/tests/cluster_failover.py
```

For a physical check, verify both consoles report radio-only mode without an
IP address. Connect the gateway to the serving voter, run `kubectl get nodes
-o wide`, and create an embedded echo pod bound to the worker. Check the
worker's uptime and pod count before and after restarting the leader, then
delete the pod and confirm the worker frees its memory. With redundant
voters also isolate one leader, check the replacement retains the object's
UID and resourceVersion, and remove quorum to verify writes fail.

### Hardware test record

The first radio-only run used an ESP32-S3 with 2 MiB PSRAM as the API
host and an Atom S3 Lite without PSRAM as the worker. Both used channel 6.
An 8 KiB heartbeat stack overflowed on the Atom. After moving 4 KiB from
the link task to that stack, both nodes reported Ready and the Atom ran
`wasm://embedded/echo`. The API board was reset with the pod running.
Deletion through the restarted API reached the worker and its free pod pool
returned from 8,344 to 81,920 bytes. The last observed worker uptime was
88.8 seconds. This was a short functional test with API authentication and
TLS off. The test used temporary firmware and both original images were
restored.

The physical run preceded the final changes to partial socket writes,
address reporting, roster checks and voter storage. Redundant leadership
was tested on hosts. Separate hardware testing is still needed for
multi-voter radio failover, storage power cuts, long-running wear, TLS
across leadership changes and S31 interoperability.

A follow-up test used the same pair on channel 11. With different link
keys the worker did not register and open connections put pressure on its
heap. The console reported insufficient memory for the IPC diagnostic
command. After matching the keys and rebooting, the worker joined and
completed five echo pod create/run/delete cycles.

With the S3 hosting a standalone hotspot, the Atom also overflowed its
8 KiB heartbeat stack on direct Wi-Fi. Three panics were captured while
the API intermittently reported Ready. The S3 worker now uses 12 KiB on
that path. After the change, both the Atom and an S31 running its existing
firmware joined the hotspot as workers. All three nodes reported Ready.
The Atom ran four direct API cycles, then three over the UDP link.
The S31 ran echo and returned to zero pods, but its API object remained
Terminating beyond 30 seconds and required force deletion during cleanup.
Treat this as an unresolved interoperability issue.

A mixed UDP run used the physical S3 and two independent simulator
processes on one Mac. The S3 started the API, then restarted and rejoined
the link. The reason for that restart was not established. Afterward,
the first simulator served the API. A ConfigMap created on it retained
its UID, resourceVersion (6) and data when that process was stopped and
the second simulator took over with the S3 online. This exercised a
physical participant in the remaining majority. The ConfigMap was
created after the S3 restart, so this run does not demonstrate recovery
of a write originally acknowledged by the board. Both simulators shared
one host and the test used the LAN, not a three-board radio network.
