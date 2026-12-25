#pragma once

// core/v1 Events: recorded by the scheduler, the node lifecycle controller and
// the API server (RegisteredNode), and accepted from kubelets through
// POST /api/v1/namespaces/{ns}/events. Identical events (same object, reason,
// message, component) merge into one record with count/lastTimestamp updated,
// and the store never holds more than `max_events` (oldest dropped first).
// Dedup and the bound are evaluated against the store itself, so several
// recorders on one store (API server, scheduler, node controller) behave as
// one bounded set.

#include "storage/store.hpp"
#include "osal/mutex.hpp"
#include "models/kube_models.hpp"

#include <string>

namespace kube32::api {

struct EventRef {
    std::string kind;          // "Pod", "Node"
    std::string name;
    std::string namespace_name; // empty for cluster-scoped objects
    std::string uid;            // may be empty when the object has none
    std::string api_version{"v1"};
};

struct EventSpec {
    EventRef involved;
    std::string reason;         // "Scheduled", "Started", "NodeNotReady"
    std::string message;
    bool warning{false};        // type: Warning vs Normal
    std::string component;      // "default-scheduler", "kubelet", "node-controller"
    std::string host;           // node name that observed it (source.host)
    // Fields a client sent that the recorder keeps as they are: action,
    // related, eventTime, series (an object, or null when there are none)
    models::JsonValue passthrough;
};

class EventRecorder {
public:
    EventRecorder(storage::Store& store, size_t max_events = 64);

    // Stores the event (or merges into an identical recent one) and returns
    // the JSON that landed in the store. Events are ephemeral (never flashed).
    // When `out_version` is non-null, it receives the revision written for
    // the event (0 if nothing was written or an oldest event was also pruned).
    std::string record(const EventSpec& spec, uint64_t* out_version = nullptr);

    // Admits a client-submitted core/v1 Event. Missing name/uid/timestamps are
    // filled in; dedup and the bound apply. False when the object is invalid.
    bool admit(const std::string& event_json, std::string& out_stored, std::string& err);

    storage::Status admit_in_namespace(const std::string& ns, const std::string& event_json, std::string& out_stored);

    size_t max_events() const { return max_; }
    size_t count() const;

    // events.k8s.io/v1 projection of a stored core/v1 Event.
    static std::string to_events_v1(const std::string& core_json);

private:
    storage::Status store_event(const std::string& ns, const EventSpec& spec, std::string& stored, uint64_t* out_version = nullptr);
    // Finds an existing event for the same object/reason/message/component.
    bool find_duplicate(const std::string& ns, const EventSpec& spec, std::string& out_key, std::string& out_json, uint64_t& version) const;
    bool enforce_bound();

    storage::Store& store_;
    size_t max_;
    mutable osal::Mutex mutex_;
};

} // namespace kube32::api
