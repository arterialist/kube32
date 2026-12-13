#pragma once

// StatefulSet, DaemonSet, Job, CronJob, HPA and PodDisruptionBudget reconciliation.
//
// StatefulSets reserve a stable Pod name per ordinal. A retiring Pod
// keeps that name until stop acknowledgement and finalization. Claims
// belong to the ordinal and survive changes in Pod or controller UID.
//
// DaemonSet: one pod per node eligible by selector, node affinity and taints.
// Each pod carries a nodeSelector on kubernetes.io/hostname, so the scheduler
// binds it to its node and checks that the node has room. Pods on nodes that
// left (or stopped matching) are deleted. Pods carry the template's revision
// (label controller-revision-hash); after a template change they are
// replaced within maxUnavailable (default 1) or maxSurge. A surge keeps
// the old Pod until its replacement has served minReadySeconds. OnDelete
// leaves replacement to the user.
//
// Jobs run fixed completions, an indexed set, or a work queue. The same
// loop handles suspension, delayed retries, deadlines and TTL cleanup.
// CronJobs reconcile first so they can record completion even for Jobs
// with a zero TTL. Pods whose owner is gone are deleted.
//
// start() runs a pass after a workload, a claim, an owned Pod or a
// Node's labels or taints change, at most every reconcile_interval_ms, and every
// resync_interval_ms without a change.

#include "storage/store.hpp"
#include "scheduler/scheduler.hpp"
#include "api/event_recorder.hpp"
#include "controller/autoscaler.hpp"
#include "controller/reconcile_trigger.hpp"
#include "controller/pod_availability.hpp"
#include "models/statefulset.hpp"
#include "osal/thread.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kube32::controller {

struct WorkloadControllerConfig {
    uint32_t reconcile_interval_ms{1000};   // shortest time between two passes
    uint32_t resync_interval_ms{30000};     // a pass at least this often
    size_t stack_bytes{16384};
    bool stack_in_psram{false};
    int core_affinity{-1};
    std::shared_ptr<api::MetricsRegistry> metrics;
};

class WorkloadController {
public:
    WorkloadController(storage::Store& store, scheduler::Scheduler* scheduler = nullptr, WorkloadControllerConfig cfg = {});
    ~WorkloadController();

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }

    // One pass over every workload (public for tests).
    void reconcile();
    void reconcile_at(uint64_t now_ms, uint64_t unix_ms);   // explicit clocks for deterministic tests
    // Passes run so far
    uint64_t passes() const { return passes_.load(); }

private:
    struct PodView {
        std::string key;
        uint64_t version{0};
        std::string owner_kind;
        std::string owner_uid;
        std::string node;
        std::string target_node;
        std::string phase;
        std::string revision;   // controller-revision-hash
        std::string tracked_uid; // Job accounting or a failed StatefulSet incarnation
        int32_t index{-1};      // Job completion index
        int32_t index_failures{0};
        int64_t restarts{0};
        uint64_t ready_id{0};
        bool terminating{false};
        bool ready{false};
        bool available{false};
    };
    struct PodRetry {
        uint64_t failed_pod{0};
        uint64_t due_ms{0};
        uint32_t delay_ms{5000};
        bool seen{false};
    };
    struct JobClock {
        // Anchor at first observation, carrying any time elapsed before
        // reboot. Subsequent adjustments to the wall clock have no effect.
        uint64_t anchor_ms{0};
        uint64_t carried_ms{0};
        bool anchored{false};
        bool finished{false};
        struct Retry {
            int64_t failures{0};
            int64_t streak{0};
            uint64_t due_ms{0};
        };
        std::map<int32_t, Retry> retries;   // -1 for the whole Job
    };
    static void task_entry(void* arg);
    void run_loop();
    void reconcile_daemonset(const std::string& key, models::JsonValue& ds, uint64_t version,
                             std::vector<PodView>& pods, uint64_t now_ms);
    void reconcile_statefulset(const std::string& key, models::JsonValue& set, uint64_t version,
                               std::vector<PodView>& pods, uint64_t now_ms);
    void reconcile_job(const std::string& key, models::JsonValue& job, uint64_t version, const std::vector<PodView>& pods,
                       uint64_t now_ms, uint64_t unix_ms);
    bool release_job_result(const PodView& pod);
    std::string create_pod(const std::string& owner_kind, const std::string& owner_api, const std::string& owner_name,
                           const std::string& owner_uid, const std::string& ns, const models::JsonValue& tmpl,
                           const std::string& pin_node, const std::string& revision, int32_t index = -1, int32_t failures = -1,
                           const models::StatefulSetPolicy* stateful = nullptr, const std::string& claim_uid = {});
    bool delete_pod(const PodView& pod);
    bool remove_pod(const PodView& pod);
    void record(const std::string& kind, const std::string& api, const std::string& name, const std::string& ns,
                const std::string& uid, const char* reason, const std::string& message, bool warning);

    storage::Store& store_;
    scheduler::Scheduler* scheduler_;
    WorkloadControllerConfig cfg_;
    api::EventRecorder events_;
    Autoscaler autoscaler_;
    std::map<std::string, JobClock> job_clocks_;
    PodAvailability availability_;
    std::map<uint64_t, PodRetry> pod_retries_;
    std::atomic<bool> budgets_{false};
    ReconcileTrigger trigger_;
    std::unique_ptr<osal::Thread> thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> passes_{0};
};

} // namespace kube32::controller
