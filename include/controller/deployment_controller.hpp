#pragma once

// apps/v1 Deployment reconciliation on the control plane: keeps
// spec.replicas pods alive from spec.template (owned through
// ownerReferences), rolls pods within availability and surge budgets,
// garbage-collects pods whose Deployment is gone, and writes a status that
// is computed from the pods that exist (readyReplicas = pods whose Ready
// condition is True, never the requested count).
//
// start() runs a pass after a Deployment or a pod a Deployment owns
// changes, at most every reconcile_interval_ms, and every
// resync_interval_ms without a change.

#include "storage/store.hpp"
#include "scheduler/scheduler.hpp"
#include "api/event_recorder.hpp"
#include "controller/reconcile_trigger.hpp"
#include "controller/pod_availability.hpp"
#include "osal/thread.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <string>

namespace kube32::controller {

struct DeploymentControllerConfig {
    uint32_t reconcile_interval_ms{1000};   // shortest time between two passes
    uint32_t resync_interval_ms{30000};     // a pass at least this often
    size_t stack_bytes{16384};
    bool stack_in_psram{false};
    int core_affinity{-1};
    size_t max_changes_per_deployment{8};   // bound controller work on small boards
};

class DeploymentController {
public:
    DeploymentController(storage::Store& store, scheduler::Scheduler* scheduler = nullptr, DeploymentControllerConfig cfg = {});
    ~DeploymentController();

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }

    // One reconciliation pass over every Deployment (public for tests).
    void reconcile();
    void reconcile_at(uint64_t now_ms);   // monotonic time, also used by deterministic tests
    // Passes run so far
    uint64_t passes() const { return passes_.load(); }

    // Stable 8-character hash of a pod template (the pod-template-hash label).
    static std::string template_hash(const std::string& template_json);

private:
    struct PodView;
    static void task_entry(void* arg);
    void run_loop();
    void reconcile_one(const std::string& key, uint64_t version, models::JsonValue& dep, std::vector<PodView>& pods, uint64_t now_ms);
    storage::Status delete_pod(const PodView& pod, bool& terminating);
    storage::Status create_pod(const models::JsonValue& tmpl, const std::string& ns, const std::string& name,
                               const std::string& uid, const std::string& hash, const std::string& set_uid,
                               std::string& pod_name);

    // Timers use uptime even on boards without a wall clock. A new controller
    // conservatively observes readiness again before spending the budget.
    struct Progress {
        int64_t generation{0};
        int64_t updated{0};
        int64_t stale{0};
        int64_t ready{0};
        int64_t available{0};
        uint64_t changed_ms{0};
        uint64_t retry_ms{0};
        uint32_t delay_ms{2000};
    };
    std::map<std::string, Progress> progress_;
    PodAvailability availability_;

    storage::Store& store_;
    scheduler::Scheduler* scheduler_;
    DeploymentControllerConfig cfg_;
    api::EventRecorder events_;
    ReconcileTrigger trigger_;
    std::unique_ptr<osal::Thread> thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> passes_{0};
};

} // namespace kube32::controller
