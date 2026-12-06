# Events between nodes

Pods exchange messages across `src/ipc/channel.cpp` over ESP-NOW and UDP port 7400. Messages go over UDP to a peer whose address is known and over ESP-NOW to a peer heard only over ESP-NOW. The simulator uses UDP on port 7400 plus the node ID. [Channel topics between nodes](../networking.md#channel-topics-between-nodes) covers delivery, fan-out, memory and errors.

## Host API

| Call | Effect | Requirement |
| --- | --- | --- |
| `k32_event_emit(topic, payload)` | Publishes up to 200 bytes to local subscribers and the peers that subscribe to the topic | `hardware.kube32.io/ipc` |
| `k32_publish(topic, payload)` | The same for up to 16 KiB | `hardware.kube32.io/ipc` |
| `kube32_channel_open(name, flags)` | Opens a receive queue for `name` | `hardware.kube32.io/ipc` |
| `kube32_channel_recv(handle, buf, cap, timeout_ms)` | Reads one frame from the queue | Open handle |
| `kube32_channel_send(handle, data, len)` | Delivers to the local queue only | Open handle |
| `k32_event(topic_ptr, topic_len, ptr, len)` | Receives topics listed in `kube32.io/event-topics` | `k32_event` and `k32_alloc` exports |

Set the pod annotation `kube32.io/event-topics: a,b` to deliver channel topics from any node to the pod's `k32_event` export. Messages queue up to `8` entries on boards without PSRAM, or `16` per pod worker (`32` with 2 workers) on boards with PSRAM. On a board with PSRAM the pod's [worker](wasm-runtime.md#pod-workers) delivers them between its ticks. On a board without PSRAM the `k32_events` thread (4 KiB of internal RAM) delivers them, on the shared interpreter stack. In the `tessera` app, `tessera-hud` publishes keystrokes with `k32_event_emit("tessera.input", ...)` and reads `tessera.events` with `kube32_channel_open` and `kube32_channel_recv`. `tessera-api` subscribes to `tessera.input` via `kube32.io/event-topics` and publishes updates on `tessera.events`, which the Ingress streams as Server-Sent Events via `kube32.io/event-stream`.

## Limits

| Item | Limit |
| --- | --- |
| `k32_event_emit` payload | 200 bytes; topic 1 to 64 bytes |
| `k32_publish` payload | 16 KiB |
| `k32_events` queue | `8` messages without PSRAM, `16` per pod worker (`32` with 2 workers) with PSRAM; stack 8 KiB PSRAM or 4 KiB internal RAM, 256 KiB on the simulator |
| Published message | 16 KiB: one frame up to 224 bytes, else frames of 1444 payload bytes |
| Reassembly | 12 fragments of 1444 bytes (32 of 224 bytes from older senders), 500 ms timeout, 2 messages in flight without PSRAM and 8 with it |
| Receive queue per channel | 8 slots of 512 bytes on hardware; 16 slots of 1024 bytes on the simulator |
| Maximum frame size | 1470 bytes; 250 bytes for a message of up to 224 bytes |
| Delivery | A message arrives whole or not at all; single-frame ESP-NOW `publish()` tries 1 retry (2 attempts total, 10 ms send semaphore timeout), UDP and multi-frame sends try 2 retries, and `HELLO`/`k32.subs` beacons use 0 retries; drops are counted (`K32_CMD:IPC`) |

## Peer discovery

Nodes send a HELLO frame carrying the node ID and name on topic `k32.hello` every 3 s on hardware, or every 2 s on the simulator, to:

- The ESP-NOW broadcast address on hardware.
- Every known peer.
- UDP seed addresses on port 7400.

A control plane's HELLO also carries its API server address: the payload is the node ID, the name, a NUL byte and `api=<address>`. A worker whose API server has not answered for 30 s dials its home address again, or the address its control plane announced in a HELLO of the last 15 s, once a kube32 API server answers `GET /version` there (a board stores the address and restarts; `kube32-sim` switches in place, see [Following the network](../cli-reference.md#following-the-network)). A `kube32-sim` worker that dials a host other than its own also sends its HELLO to the UDP broadcast address on port 7400, so that a control plane that does not know its address adds it as a peer and sends it the API address.

A node announces its subscriptions on topic `k32.subs` with each HELLO and when they change: its node ID (`u32`), the bytes a second it takes (`u32`: `0` for no limit, 48 KiB on a board without PSRAM), its maximum accepted frame length (`u32`, `rx_max_frame`), then the FNV-1a hash of every topic it subscribes to (`u32` each). Publishers send a topic only to the nodes that subscribe to it, no faster than they take, and every topic to a node whose last announcement is older than 20 s or that announces none. The `k32_ipc_disp` dispatcher task runs on Core 0 at priority 6 and drains all pending incoming RX frames and message queues before sending periodic `HELLO` and `k32.subs` beacons.

Workers seed the control plane address at boot (ESP32 workers also seed `255.255.255.255:7400`). Every 10 s, the control plane reads node objects and seeds the `InternalIP` of each registered node on UDP port 7400. UDP seeding routes traffic when boards sit on different access points or Wi-Fi channels and cannot receive ESP-NOW broadcast frames. On the simulator, pass `--peer name:id:port` to add static UDP peers. Peer entries stay in memory, but `publish()` skips ESP-NOW peers silent for more than 15 s so unreachable radios do not stall local publishes. ESP-NOW runs unencrypted at 24 Mbps.

## Frame format

Defined as a packed little-endian struct in `include/ipc/channel.hpp`:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Magic `K32C` (`0x4332334B` as little-endian `u32`) |
| 4 | 1 | Version `1` |
| 5 | 1 | Flags: `0x01` fragment, `0x02` first, `0x04` last, `0x08` ack unused, `0x10` HELLO, `0x20` large (`1444`-byte chunk in a `1470`-byte frame), `0x40` mid (`520`-byte chunk in a `546`-byte frame; else `224`-byte chunk) |
| 6 | 2 | Sequence number |
| 8 | 4 | FNV-1a hash of channel or topic name |
| 12 | 4 | FNV-1a hash of sending pod |
| 16 | 4 | FNV-1a hash of target pod, ignored on receive |
| 20 | 1 | Fragment index |
| 21 | 1 | Fragment count |
| 22 | 2 | Payload length, 0 to 224, or 0 to 1444 with the large flag |
| 24 | n | Payload |
| 24 + n | 2 | CRC-16/CCITT-FALSE, polynomial `0x1021`, initial `0xFFFF`, over header and payload |

Frames with an invalid magic, version, length, or CRC are dropped.

## Limitations

`kube32_channel_send` delivers only to the local node; use `k32_event_emit` to reach other boards.
