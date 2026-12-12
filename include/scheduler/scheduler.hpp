#pragma once

#include "storage/store.hpp"
#include "osal/thread.hpp"
#include "osal/mutex.hpp"

#include <string>
#include <vector>
#include <memory>
#include <cstdint>
#include <atomic>

namespace kube32::scheduler {

struct ResourceSpec {
    uint64_t memory_bytes{0};
    uint64_t psram_bytes{0};
    uint32_t gpio_pins{0};
    uint32_t i2c_buses{0};
    uint32_t uart_ports{0};
    uint32_t adc_channels{0};
    uint32_t rmt_tx_channels{0};
    uint32_t rmt_rx_channels{0};
    uint64_t cpu_milli{0};
    // A node's allocatable pods (0: it reports none, no limit), or the pods
    // bound to it that have not finished
    uint32_t pods{0};
};

struct ScheduleResult {
    bool scheduled{false};
    std::string target_node;
    std::string failure_reason;
};

enum class ScoringStrategy {
    LeastAllocated,
    BestFit
};

struct SchedulerConfig {
    ScoringStrategy strategy{ScoringStrategy::LeastAllocated};
    // The loop runs after a Pod or Namespace changes or a Node changes
    // what the filters read, at most every reconcile_interval_ms, and every
    // resync_interval_ms without a change (kube-scheduler's 5 minutes: an
    // attempt costs about 0.3 s on the board). A pod that does not fit is
    // tried again after such a change once its back-off is over:
    // backoff_initial_ms, doubled per attempt up to backoff_max_ms.
    uint32_t reconcile_interval_ms{1000};
    uint32_t resync_interval_ms{300000};
    uint32_t backoff_initial_ms{1000};
    uint32_t backoff_max_ms{10000};
    uint32_t node_heartbeat_timeout_ms{30000};
    float weight_memory{1.0f};
    float weight_gpio{0.5f};
    float weight_role{0.2f};
};

class Predicate {
public:
    virtual ~Predicate() = default;
    virtual const char* name() const = 0;
    virtual bool evaluate(const std::string& pod_json,
                          const std::string& node_json,
                          const ResourceSpec& pod_req,
                          const ResourceSpec& node_allocatable,
                          const ResourceSpec& node_allocated,
                          std::string& failure_reason) = 0;
};

class NodeSchedulablePredicate : public Predicate {
public:
    const char* name() const override { return "NodeSchedulable"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class NodeMemoryPredicate : public Predicate {
public:
    const char* name() const override { return "NodeMemory"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class NodeCpuPredicate : public Predicate {
public:
    const char* name() const override { return "NodeCPU"; }
    bool evaluate(const std::string&, const std::string&, const ResourceSpec& request,
                  const ResourceSpec& allocatable, const ResourceSpec& allocated,
                  std::string& failure_reason) override;
};

class NodePSRAMPredicate : public Predicate {
public:
    const char* name() const override { return "NodePSRAM"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class NodePeripheralPredicate : public Predicate {
public:
    const char* name() const override { return "NodePeripheral"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

// Allocatable pods: a node runs at most that many pods ("Too many pods")
class NodePodCountPredicate : public Predicate {
public:
    const char* name() const override { return "NodePodCount"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class NodeSelectorPredicate : public Predicate {
public:
    const char* name() const override { return "NodeSelector"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class NodeNamePredicate : public Predicate {
public:
    const char* name() const override { return "NodeName"; }
    bool evaluate(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated,
                  std::string& failure_reason) override;
};

class Scorer {
public:
    virtual ~Scorer() = default;
    virtual const char* name() const = 0;
    virtual int64_t score(const std::string& pod_json,
                          const std::string& node_json,
                          const ResourceSpec& pod_req,
                          const ResourceSpec& node_allocatable,
                          const ResourceSpec& node_allocated) = 0;
};

class LeastAllocatedScorer : public Scorer {
public:
    const char* name() const override { return "LeastAllocated"; }
    int64_t score(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated) override;
};

class BestFitScorer : public Scorer {
public:
    const char* name() const override { return "BestFit"; }
    int64_t score(const std::string& pod_json,
                  const std::string& node_json,
                  const ResourceSpec& pod_req,
                  const ResourceSpec& node_allocatable,
                  const ResourceSpec& node_allocated) override;
};

// Besides the predicates and scorers, every evaluation reads two pod
// annotations with the node documents it parses anyway: a hardware-following
// pod (kube32.io/placement: hardware) fits only a node that offers every
// device of its current step (kube32.io/needs), whatever else its spec lists
// ("Insufficient hardware.kube32.io/<device>"), and with
// kube32.io/prefer-nodes a node that matches an earlier entry scores above
// one that matches a later entry or none, whatever the scorers say.
class Scheduler {
public:
    virtual ~Scheduler() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool is_running() const = 0;

    // Evaluates a pod and updates store atomically
    virtual ScheduleResult schedule_pod(const std::string& pod_name, const std::string& pod_namespace) = 0;

    // Choose a node and insert the Pod under the same lock as other
    // bindings. An unschedulable Pod is still stored, with its condition.
    // A pre-bound API Pod bypasses selection but serializes its insertion.
    virtual storage::Status create_pod(const std::string& key, std::string& manifest,
                                       uint64_t* version = nullptr, bool bind = true) = 0;

    // Evaluates and mutates a manifest in place, without reserving capacity.
    // Use create_pod for new Pods and pick_node for a read-only preview.
    virtual ScheduleResult schedule_pod_manifest(std::string& in_out_pod_json) = 0;

    // The node a binding of the pod would choose, never `exclude_node`
    // (empty: none excluded). An existing Pod identified by namespace,
    // name and UID leaves its old binding for this calculation.
    // Nothing is written and no event is recorded.
    virtual ScheduleResult pick_node(const std::string& pod_json, const std::string& exclude_node) {
        (void)pod_json;
        (void)exclude_node;
        return {};
    }

    // One pass of the loop: binds unbound pods (and pods whose node was
    // deleted) that are due: never tried, changed since their last attempt,
    // or past their back-off
    virtual void reconcile_cluster() = 0;

    virtual void add_predicate(std::shared_ptr<Predicate> predicate) = 0;
    virtual void add_scorer(std::shared_ptr<Scorer> scorer, float weight) = 0;
};

// Factory creation
std::unique_ptr<Scheduler> create_scheduler(storage::Store& store, SchedulerConfig config = {});

// Utility functions
uint64_t parse_quantity(const std::string& val);
ResourceSpec extract_pod_resource_requests(const std::string& pod_json);
ResourceSpec extract_node_allocatable(const std::string& node_json);
ResourceSpec calculate_node_allocated_resources(storage::Store& store, const std::string& node_name, const std::string& exclude_pod_key = "");

} // namespace kube32::scheduler
