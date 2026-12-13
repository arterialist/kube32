#pragma once

// Which store keys reach flash, and how soon.
//
//   Ephemeral  Leases and Events: rewritten every few seconds and rebuilt by
//              their writers after a restart; kept in RAM only.
//   Deferred   Nodes: the kubelet heartbeat rewrites status (allocatable
//              memory, heartbeat conditions) every few seconds. A change to
//              labels, non-telemetry annotations, taints, spec or the
//              Ready condition, is written like any other object; heartbeat
//              churn is written at most once per deferred interval.
//              Quota, autoscaler and ReplicaSet status use the same interval.
//              All metadata and spec changes are written on commit.
//   Immediate  Everything else: written within the flush delay (one second),
//              several changes to one key in that window coalesce.
//   FlashOnly  Keys under /blobs/: large values written once and read
//              rarely (the pieces of inline images, api/inline_images.hpp).
//              Written like Immediate keys; once the flash journal holds a
//              value it leaves RAM and reads come from the journal. Without
//              a journal the value stays in RAM.

#include <cstdint>
#include <string>

namespace kube32::storage {

enum class PersistClass { Ephemeral, Immediate, Deferred, FlashOnly };

// Prefix of the FlashOnly keys
constexpr const char* kFlashOnlyPrefix = "/blobs/";

PersistClass persist_class(const std::string& key);

// For Deferred keys: a fingerprint of the parts of `json` that must not wait
// (Node spec, labels, annotations, UID and Ready status, or quota, autoscaler
// and ReplicaSet spec and metadata excluding the storage revision).
uint64_t durable_fingerprint(const std::string& key, const std::string& json);

} // namespace kube32::storage
