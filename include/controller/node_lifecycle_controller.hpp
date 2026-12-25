#pragma once

// Node health from Lease objects (coordination.k8s.io/v1, namespace
// kube-node-lease), as kube-controller-manager's node lifecycle controller
// derives it, and eviction by NoExecute taint, as its taint manager does it.
//
// A kubelet renews its Lease every heartbeat. The controller notes when it
// sees spec.renewTime change (the arrival time on this node's monotonic clock,
// so the boards' wall clocks need not agree) and marks the node NotReady
// (Ready=Unknown, reason NodeStatusUnknown, taint
// node.kubernetes.io/unreachable:NoSchedule) once no renewal has been seen
// for spec.leaseDurationSeconds. A Ready Pod on that node goes unready
// immediately. Only the kubelet can confirm it Ready again. After a further delay it adds
// node.kubernetes.io/unreachable:NoExecute with timeAdded. A pod on the node
// is evicted for rescheduling at once when no toleration of the pod matches
// that taint, once the matching toleration's tolerationSeconds have passed
// since the taint was added, and never when that toleration has no
// tolerationSeconds. The API server gives pods 300 s; DaemonSet pods are not
// evicted. An evicted pod with a Saved periodic checkpoint gets the
// annotation kube32.io/restore-from naming the latest one, so the node it is
// bound to next restores it (controller/checkpoint_controller.hpp). A renewal clears both taints and the pods that are still bound
// stay. The kubelet's next status update restores Ready. Other NoExecute
// taints trigger normal Pod deletion so a live kubelet can terminate it.
//
// Leases are not persisted. After a control-plane restart a node whose
// stored Ready condition was True gets a full lease duration from the moment
// the controller first sees it: it had no control plane to renew against. A
// node that was already NotReady stays NotReady, and the delay to the
// NoExecute taint runs from the condition's lastTransitionTime when the wall
// clock allows, otherwise from the restart. Tolerations of a NoExecute taint
// that is already on the node run from its timeAdded in the same way.

#include "storage/store.hpp"
#include "api/event_recorder.hpp"
#include "osal/thread.hpp"
#include "osal/mutex.hpp"

#include <string>
#include <tuple>
#include "models/kube_models.hpp"
#include <map>
#include <atomic>
#include <functional>
#include <memory>
#include <cstdint>

namespace kube32::controller {

struct NodeLifecycleConfig {
    uint32_t check_interval_ms{1000};
    // Lease duration assumed when a Lease does not state one, and for a node
    // that has not renewed since this controller started
    uint32_t not_ready_threshold_ms{15000};
    // Time since the last renewal after which the NoExecute taint is added
    // (the delay after NotReady is this minus the lease duration, at least 0)
    uint32_t eviction_threshold_ms{30000};
    // Wall clock in Unix milliseconds, 0 while unset: timeAdded and
    // lastTransitionTime. Empty: osal::System::get_unix_time_ms.
    std::function<uint64_t()> unix_time_ms;
};

class NodeLifecycleController {
public:
    explicit NodeLifecycleController(storage::Store& store, NodeLifecycleConfig config = {});
    ~NodeLifecycleController();

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }

    // One pass over every Node. `now_ms` is the monotonic clock (0: read it).
    void reconcile_nodes(uint64_t now_ms = 0);

    // Monotonic time at which the controller last saw the node's lease
    // renewed (0 when it has not seen one).
    uint64_t last_renewal_seen(const std::string& node_name) const;

private:
    struct NodeHealth {
        std::string renew_marker;     // spec.renewTime (or resourceVersion without one) last seen
        uint64_t probe_ms{0};         // when the marker last changed; 0: expired already
        uint64_t grace_ms{0};         // lease duration
        bool not_ready{false};
        uint64_t not_ready_since_ms{0};
        bool no_execute{false};         // the unreachable NoExecute taint is on the node
        uint64_t no_execute_seen_ms{0}; // when the controller added it, or first saw it
        uint64_t no_execute_age_ms{0};  // its age at no_execute_seen_ms (from timeAdded)
        uint64_t last_node_version{0};
        uint64_t last_lease_version{0};
        bool cached_has_custom_taints{false};
        bool cached_unreachable_schedule{false};
        bool cached_stored_taint{false};
        std::string cached_taint_added;
    };

    static void task_entry(void* arg);
    void run_loop();

    void mark_not_ready(const std::string& node_name, uint64_t since_ms);
    void mark_recovered(const std::string& node_name);
    struct Unreachable { bool no_execute; uint64_t no_execute_ms; };
    using Taints = std::map<std::string, std::vector<models::JsonValue>>;
    using Timer = std::tuple<std::string, std::string, std::string, std::string>; // Pod UID, node, taint key, value
    std::map<Timer, uint64_t> tolerated_since_;
    void reconcile_pods(const std::map<std::string, Unreachable>& lost, const Taints& custom, uint64_t now);
    bool update_node(const std::string& node_name, bool not_ready, bool no_execute, uint64_t no_execute_for_ms = 0);
    uint64_t wall_clock_ms() const;
    void record_node_event(const std::string& node_name, const char* reason, const std::string& message, bool warning);

    storage::Store& store_;
    NodeLifecycleConfig config_;
    std::unique_ptr<osal::Thread> thread_;
    std::atomic<bool> running_{false};
    mutable osal::Mutex mutex_;
    std::map<std::string, NodeHealth> nodes_;
    api::EventRecorder events_;
};

} // namespace kube32::controller
