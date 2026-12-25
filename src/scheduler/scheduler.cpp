#include "scheduler/scheduler.hpp"
#include "models/resources.hpp"
#include "topology.hpp"
#include "scheduler/peripheral_placement.hpp"
#include "api/event_recorder.hpp"
#include "controller/reconcile_trigger.hpp"
#include "controller/local_volume.hpp"
#include "controller/limit_range.hpp"
#include "models/kube_models.hpp"
#include "models/availability.hpp"
#include "models/image.hpp"
#include "models/json_view.hpp"
#include "models/firmware.hpp"
#include "models/migration.hpp"
#include "models/placement.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <cstdlib>

namespace kube32::scheduler {

uint64_t parse_quantity(const std::string& val) {
    return models::parse_quantity(val);
}

static void add_resource(uint64_t& total, uint64_t amount) {
    total += std::min(amount, UINT64_MAX - total);
}

static ResourceSpec pod_resource_requests(const models::JsonValue& doc, PeripheralRequest& io);

ResourceSpec extract_pod_resource_requests(const std::string& pod_json) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(pod_json, doc, err) || !doc.is_object()) {
        ResourceSpec spec;
        spec.memory_bytes = models::kDefaultLinearMemory;
        return spec;
    }
    PeripheralRequest request;
    return pod_resource_requests(doc, request);
}

static ResourceSpec pod_resource_requests(const models::JsonValue& doc, PeripheralRequest& io) {
    ResourceSpec spec;
    const models::JsonValue* spec_val = doc.get("spec");
    if (!spec_val || !spec_val->is_object()) {
        spec.memory_bytes = models::kDefaultLinearMemory;
        return spec;
    }

    const models::JsonValue* containers = spec_val->get("containers");
    if (!containers || !containers->is_array()) {
        spec.memory_bytes = models::kDefaultLinearMemory;
        return spec;
    }

    uint64_t total_mem = 0;
    uint64_t total_psram = 0;
    for (const auto& c : containers->items()) {
        const auto memory = models::container_memory(c);
        add_resource(total_mem, memory.request);
        add_resource(total_psram, memory.psram);
        add_resource(spec.cpu_milli, models::container_cpu(c).request);
    }
    io.read(doc, spec);
    spec.memory_bytes = (total_mem > 0) ? total_mem : models::kDefaultLinearMemory;
    // Pod Overhead: what the runtime takes beyond the containers' requests
    // (set at admission), counted as Kubernetes' scheduler counts it
    if (const models::JsonValue* overhead = spec_val->get("overhead"); overhead && overhead->is_object()) {
        add_resource(spec.memory_bytes, models::quantity(overhead->get("memory")).value);
        add_resource(spec.cpu_milli, models::milli_quantity(overhead->get("cpu")).value);
    }
    spec.psram_bytes = total_psram;
    return spec;
}

static ResourceSpec node_allocatable(const models::JsonValue& doc) {
    ResourceSpec spec;
    const models::JsonValue* status = doc.get("status");
    if (!status || !status->is_object()) {
        // No reported status means no known capacity: nothing fits until the
        // kubelet reports what the board actually has.
        return spec;
    }

    const models::JsonValue* alloc = status->get("allocatable");
    if (!alloc || !alloc->is_object()) {
        alloc = status->get("capacity");
    }
    if (!alloc || !alloc->is_object()) {
        // No reported status means no known capacity: nothing fits until the
        // kubelet reports what the board actually has.
        return spec;
    }

    // A resource the node does not list is a resource it does not have.
    spec.memory_bytes = models::quantity(alloc->get("memory")).value;
    const auto cpu = models::milli_quantity(alloc->get("cpu"));
    if (cpu.valid && !cpu.fractional && cpu.value <= UINT32_MAX) spec.cpu_milli = cpu.value;
    auto value = [&](const char* key, const char* alias = nullptr) {
        const auto* v = alloc->get(key);
        return models::quantity(!v && alias ? alloc->get(alias) : v).value;
    };
    auto count = [&](const char* key, const char* alias = nullptr) {
        return static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, value(key, alias)));
    };
    spec.gpio_pins = count("esp32.io/gpio", "esp.io/gpio");
    spec.i2c_buses = count("esp32.io/i2c", "esp.io/i2c");
    spec.uart_ports = count("esp32.io/uart", "esp.io/uart");
    spec.adc_channels = count("esp32.io/adc", "esp.io/adc");
    spec.rmt_tx_channels = count("esp32.io/rmt-tx", "esp.io/rmt-tx");
    spec.rmt_rx_channels = count("esp32.io/rmt-rx", "esp.io/rmt-rx");
    spec.psram_bytes = value("esp32.io/psram", "esp.io/psram");
    spec.pods = count("pods");
    return spec;
}

ResourceSpec extract_node_allocatable(const std::string& node_json) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(node_json, doc, err) || !doc.is_object()) return {};
    return node_allocatable(doc);
}

static uint64_t resource_version_of(const models::JsonValue& doc) {
    const models::JsonValue* meta = doc.get("metadata");
    std::string rv = meta ? meta->get_string("resourceVersion", "") : "";
    return rv.empty() ? 0 : std::strtoull(rv.c_str(), nullptr, 10);
}

static bool container_running(const models::JsonValue* status) {
    const models::JsonValue* css = status ? status->get("containerStatuses") : nullptr;
    if (!css || !css->is_array() || css->items().empty()) return false;
    for (const auto& cs : css->items()) {
        const models::JsonValue* state = cs.get("state");
        if (!state || !state->get("running")) return false;
    }
    return true;
}

struct NodeUse {
    uint64_t version{0};
    ResourceSpec allocated;
    std::unique_ptr<BoardPeripherals> hardware;
    size_t index{0};
};
using NodeUsage = std::map<std::string, NodeUse>;

// What the pods bound to each node in the map (name -> the
// resourceVersion of its last status write) take of its allocatable
// figures; one list of the pods serves every node.
//   Memory and PSRAM: allocatable is fixed (what pods can be given with no
//   pod running), so every bound pod that has not terminated counts, with
//   its requests and its Pod Overhead, as Kubernetes' scheduler counts them.
//   Pins, buses and channels: the kubelet reports what is unclaimed, so pods
//   it was already running when it last reported are inside the figure.
//   What the scheduler still subtracts are pods its kubelet has not started
//   (Pending), containers waiting to restart, and pods that started after
//   the node's last status write (the store's resourceVersion is one global
//   counter, so a pod written after the node is newer than its report).
static bool unquote_plain_string(std::string_view raw, std::string_view& out) {
    if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return false;
    const std::string_view inner = raw.substr(1, raw.size() - 2);
    if (inner.find('\\') != std::string_view::npos) return false;
    out = inner;
    return true;
}

static void account_pods(storage::Store& store, NodeUsage& nodes, const std::string& exclude_pod_key,
                         Topology* topology = nullptr, const models::JsonValue* preview = nullptr) {
    const auto* moving = preview ? preview->get("uid") : nullptr;
    // Each pod is read in place and parsed once; unbound, non-target-node and
    // terminal pods are fast-skipped via member_view before full DOM parsing.
    store.visit_versioned("/registry/pods/", [&](const std::string& key, const std::string& json, uint64_t version) {
        if (!exclude_pod_key.empty() && key == exclude_pod_key) return true;

        const auto spec_view = models::member_view(json, "spec");
        if (!spec_view.empty() && spec_view.front() == '{') {
            const auto node_view = models::member_view(spec_view, "nodeName");
            if (node_view.empty() || node_view == "null" || node_view == "\"\"" || node_view == "\"<none>\"") {
                return true;
            }
            std::string_view node_sv;
            if (unquote_plain_string(node_view, node_sv)) {
                auto it = nodes.find(std::string(node_sv));
                if (it == nodes.end()) return true;
            }
        }
        const auto status_view = models::member_view(json, "status");
        if (!status_view.empty() && status_view.front() == '{') {
            const auto phase_view = models::member_view(status_view, "phase");
            if (phase_view == "\"Succeeded\"" || phase_view == "\"Failed\"") return true;
        }

        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(json, doc, err) || !doc.is_object()) return true;

        const models::JsonValue* spec = doc.get("spec");
        if (!spec || !spec->is_object()) return true;
        // A checkpoint preview transfers the same Pod. Counting its old
        // binding would make a move look like an additional replica.
        if (moving && moving->is_string() && !moving->string().empty()) {
            const auto* meta = doc.get("metadata");
            const auto* uid = meta ? meta->get("uid") : nullptr;
            if (uid && uid->string() == moving->string() && meta->get_string("name") == preview->get_string("name") &&
                meta->get_string("namespace", "default") == preview->get_string("namespace", "default")) return true;
        }

        auto node = nodes.find(spec->get_string("nodeName", ""));
        if (node == nodes.end()) return true;
        const uint64_t node_rv = node->second.version;

        const models::JsonValue* status = doc.get("status");
        std::string phase = status ? status->get_string("phase", "") : "";
        if (phase == "Succeeded" || phase == "Failed") return true;
        // Even a Pod with no affinity rules must honor the anti-affinity
        // of Pods that already occupy this domain.
        if (topology) topology->account(node->second.index, doc);
        node->second.allocated.pods++;   // a pod count is not in any report: every bound pod counts

        PeripheralRequest io;
        ResourceSpec req = pod_resource_requests(doc, io);
        ResourceSpec& used = node->second.allocated;
        add_resource(used.memory_bytes, req.memory_bytes);
        add_resource(used.psram_bytes, req.psram_bytes);
        add_resource(used.cpu_milli, req.cpu_milli);

        const bool reflected = phase == "Running" && container_running(status) && node_rv > 0 &&
                               (version ? version : resource_version_of(doc)) < node_rv;
        if (node->second.hardware) node->second.hardware->account(io, reflected, req);
        if (reflected) return true;
        used.gpio_pins += std::min(req.gpio_pins, UINT32_MAX - used.gpio_pins);
        used.i2c_buses += std::min(req.i2c_buses, UINT32_MAX - used.i2c_buses);
        used.uart_ports += std::min(req.uart_ports, UINT32_MAX - used.uart_ports);
        used.rmt_tx_channels += std::min(req.rmt_tx_channels, UINT32_MAX - used.rmt_tx_channels);
        used.rmt_rx_channels += std::min(req.rmt_rx_channels, UINT32_MAX - used.rmt_rx_channels);
        used.adc_channels += std::min(req.adc_channels, UINT32_MAX - used.adc_channels);
        return true;
    });
}

ResourceSpec calculate_node_allocated_resources(storage::Store& store, const std::string& node_name, const std::string& exclude_pod_key) {
    uint64_t node_rv = 0;
    {
        std::string node_json;
        store.get_extended("/registry/nodes/" + node_name, node_json, &node_rv);
    }
    NodeUsage nodes;
    nodes[node_name].version = node_rv;
    account_pods(store, nodes, exclude_pod_key);
    return nodes.begin()->second.allocated;
}

// =============================================================================
// Standard Predicates Implementations
// =============================================================================

static bool schedulable(const models::JsonValue& doc, const models::JsonValue* pod_spec, std::string& failure_reason) {
    if (models::firmware_update_pending(doc)) {
        failure_reason = "node(s) were updating firmware";
        return false;
    }
    const models::JsonValue* spec = doc.get("spec");
    if (spec && spec->get_bool("unschedulable", false) && (!pod_spec || !models::tolerates_cordon(*pod_spec))) {
        failure_reason = "node(s) were unschedulable";
        return false;
    }

    const models::JsonValue* status = doc.get("status");
    if (!status || !status->is_object()) {
        failure_reason = "node(s) were not ready";
        return false;
    }

    const models::JsonValue* conds = status->get("conditions");
    if (!conds || !conds->is_array()) {
        failure_reason = "node(s) were not ready";
        return false;
    }

    bool is_ready = false;
    for (const auto& c : conds->items()) {
        if (c.is_object() && c.get_string("type") == "Ready") {
            if (c.get_string("status") == "True") {
                is_ready = true;
            }
            break;
        }
    }

    if (!is_ready) {
        failure_reason = "node(s) were not ready";
        return false;
    }
    return true;
}

bool NodeSchedulablePredicate::evaluate(const std::string& pod_json,
                                       const std::string& node_json,
                                       const ResourceSpec&,
                                       const ResourceSpec&,
                                       const ResourceSpec&,
                                       std::string& failure_reason) {
    models::JsonValue doc;
    std::string err;
    if (!models::parse_json(node_json, doc, err) || !doc.is_object()) {
        failure_reason = "node(s) could not be read";
        return false;
    }
    models::JsonValue pod;
    models::parse_json(pod_json, pod, err);
    return schedulable(doc, pod.get("spec"), failure_reason);
}

bool NodeMemoryPredicate::evaluate(const std::string&,
                                   const std::string&,
                                   const ResourceSpec& pod_req,
                                   const ResourceSpec& node_allocatable,
                                   const ResourceSpec& node_allocated,
                                   std::string& failure_reason) {
    uint64_t available = (node_allocatable.memory_bytes >= node_allocated.memory_bytes) 
        ? (node_allocatable.memory_bytes - node_allocated.memory_bytes) : 0;
    if (available < pod_req.memory_bytes) {
        failure_reason = "Insufficient memory";
        return false;
    }
    return true;
}

bool NodeCpuPredicate::evaluate(const std::string&, const std::string&, const ResourceSpec& request,
                                const ResourceSpec& allocatable, const ResourceSpec& allocated,
                                std::string& failure_reason) {
    if (request.cpu_milli <= allocatable.cpu_milli - std::min(allocatable.cpu_milli, allocated.cpu_milli))
        return true;
    failure_reason = "Insufficient cpu";
    return false;
}

bool NodePSRAMPredicate::evaluate(const std::string&,
                                  const std::string&,
                                  const ResourceSpec& pod_req,
                                  const ResourceSpec& node_allocatable,
                                  const ResourceSpec& node_allocated,
                                  std::string& failure_reason) {
    if (pod_req.psram_bytes == 0) return true;
    uint64_t available = (node_allocatable.psram_bytes >= node_allocated.psram_bytes)
        ? (node_allocatable.psram_bytes - node_allocated.psram_bytes) : 0;
    if (available < pod_req.psram_bytes) {
        failure_reason = "Insufficient esp32.io/psram";
        return false;
    }
    return true;
}

bool NodePeripheralPredicate::evaluate(const std::string&,
                                       const std::string&,
                                       const ResourceSpec& pod_req,
                                       const ResourceSpec& node_allocatable,
                                       const ResourceSpec& node_allocated,
                                       std::string& failure_reason) {
    uint32_t avail_gpio = (node_allocatable.gpio_pins >= node_allocated.gpio_pins)
        ? (node_allocatable.gpio_pins - node_allocated.gpio_pins) : 0;
    if (avail_gpio < pod_req.gpio_pins) {
        failure_reason = "Insufficient esp32.io/gpio";
        return false;
    }

    uint32_t avail_i2c = (node_allocatable.i2c_buses >= node_allocated.i2c_buses)
        ? (node_allocatable.i2c_buses - node_allocated.i2c_buses) : 0;
    if (avail_i2c < pod_req.i2c_buses) {
        failure_reason = "Insufficient esp32.io/i2c";
        return false;
    }

    uint32_t avail_uart = (node_allocatable.uart_ports >= node_allocated.uart_ports)
        ? (node_allocatable.uart_ports - node_allocated.uart_ports) : 0;
    if (avail_uart < pod_req.uart_ports) {
        failure_reason = "Insufficient esp32.io/uart";
        return false;
    }

    uint32_t avail_adc = (node_allocatable.adc_channels >= node_allocated.adc_channels)
        ? (node_allocatable.adc_channels - node_allocated.adc_channels) : 0;
    if (avail_adc < pod_req.adc_channels) {
        failure_reason = "Insufficient esp32.io/adc";
        return false;
    }

    uint32_t avail_rmt_tx = (node_allocatable.rmt_tx_channels >= node_allocated.rmt_tx_channels)
        ? (node_allocatable.rmt_tx_channels - node_allocated.rmt_tx_channels) : 0;
    if (avail_rmt_tx < pod_req.rmt_tx_channels) {
        failure_reason = "Insufficient esp32.io/rmt-tx";
        return false;
    }

    uint32_t avail_rmt_rx = (node_allocatable.rmt_rx_channels >= node_allocated.rmt_rx_channels)
        ? (node_allocatable.rmt_rx_channels - node_allocated.rmt_rx_channels) : 0;
    if (avail_rmt_rx < pod_req.rmt_rx_channels) {
        failure_reason = "Insufficient esp32.io/rmt-rx";
        return false;
    }

    return true;
}

bool NodePodCountPredicate::evaluate(const std::string&,
                                     const std::string&,
                                     const ResourceSpec&,
                                     const ResourceSpec& node_allocatable,
                                     const ResourceSpec& node_allocated,
                                     std::string& failure_reason) {
    if (node_allocatable.pods == 0 || node_allocated.pods < node_allocatable.pods) return true;
    failure_reason = "Too many pods";
    return false;
}

static bool matches_selector(const models::JsonValue& pod_doc, const models::JsonValue& node_doc, std::string& failure_reason) {
    const auto* spec = pod_doc.get("spec");
    if (!spec || models::matches_node_selector(*spec, node_doc)) return true;
    failure_reason = "node(s) didn't match Pod's node affinity/selector";
    return false;
}

bool NodeSelectorPredicate::evaluate(const std::string& pod_json,
                                     const std::string& node_json,
                                     const ResourceSpec&,
                                     const ResourceSpec&,
                                     const ResourceSpec&,
                                     std::string& failure_reason) {
    models::JsonValue pod_doc;
    std::string err;
    if (!models::parse_json(pod_json, pod_doc, err) || !pod_doc.is_object()) return true;

    models::JsonValue node_doc;
    if (!models::parse_json(node_json, node_doc, err) || !node_doc.is_object()) {
        failure_reason = "node(s) could not be read";
        return false;
    }

    return matches_selector(pod_doc, node_doc, failure_reason);
}

static bool matches_pin(const models::JsonValue& pod_doc, const std::string& nname, std::string& failure_reason) {
    const models::JsonValue* spec = pod_doc.get("spec");
    if (!spec || !spec->is_object()) return true;

    std::string node_name_pin = spec->get_string("nodeName", "");
    if (node_name_pin.empty() || node_name_pin == "<none>") return true;

    if (nname != node_name_pin) {
        failure_reason = "node(s) didn't match the requested node name";
        return false;
    }
    return true;
}

bool NodeNamePredicate::evaluate(const std::string& pod_json,
                                 const std::string& node_json,
                                 const ResourceSpec&,
                                 const ResourceSpec&,
                                 const ResourceSpec&,
                                 std::string& failure_reason) {
    models::JsonValue pod_doc;
    std::string err;
    if (!models::parse_json(pod_json, pod_doc, err) || !pod_doc.is_object()) return true;

    models::JsonValue node_doc;
    if (!models::parse_json(node_json, node_doc, err) || !node_doc.is_object()) {
        failure_reason = "node(s) could not be read";
        return false;
    }

    const models::JsonValue* meta = node_doc.get("metadata");
    std::string nname = meta ? meta->get_string("name", "") : "";
    return matches_pin(pod_doc, nname, failure_reason);
}

// =============================================================================
// Standard Scorers Implementations
// =============================================================================

static int64_t remaining_percent(uint64_t capacity, uint64_t used, uint64_t requested) {
    if (used >= capacity || requested >= capacity - used) return 0;
    const auto left = capacity - used - requested;
    if (left <= UINT64_MAX / 100) return static_cast<int64_t>(left * 100 / capacity);
    return static_cast<int64_t>(100.0 * left / capacity);
}

int64_t LeastAllocatedScorer::score(const std::string&,
                                   const std::string&,
                                   const ResourceSpec& pod_req,
                                   const ResourceSpec& node_allocatable,
                                   const ResourceSpec& node_allocated) {
    const auto mem = remaining_percent(node_allocatable.memory_bytes, node_allocated.memory_bytes, pod_req.memory_bytes);
    const auto gpio = node_allocatable.gpio_pins ?
        remaining_percent(node_allocatable.gpio_pins, node_allocated.gpio_pins, pod_req.gpio_pins) : 100;
    if (!pod_req.cpu_milli) return (mem + gpio) / 2;
    return (mem + gpio + remaining_percent(node_allocatable.cpu_milli, node_allocated.cpu_milli, pod_req.cpu_milli)) / 3;
}

int64_t BestFitScorer::score(const std::string&,
                             const std::string&,
                             const ResourceSpec& pod_req,
                             const ResourceSpec& node_allocatable,
                             const ResourceSpec& node_allocated) {
    if (node_allocatable.memory_bytes == 0) return 0;
    const auto mem = remaining_percent(node_allocatable.memory_bytes, node_allocated.memory_bytes, pod_req.memory_bytes);
    if (!pod_req.cpu_milli) return 100 - mem;
    return 100 - (mem + remaining_percent(node_allocatable.cpu_milli, node_allocated.cpu_milli, pod_req.cpu_milli)) / 2;
}

// =============================================================================
// Scheduler Implementation
// =============================================================================

// What the filters read of a Node: its labels, spec (cordon, taints),
// Ready condition and allocatable resources
static uint64_t node_fingerprint(const models::JsonValue& node) {
    const models::JsonValue* meta = node.get("metadata");
    const models::JsonValue* labels = meta ? meta->get("labels") : nullptr;
    const auto* ann = meta ? meta->get("annotations") : nullptr;
    const models::JsonValue* spec = node.get("spec");
    const models::JsonValue* status = node.get("status");
    const models::JsonValue* allocatable = status ? status->get("allocatable") : nullptr;
    if (status && (!allocatable || !allocatable->is_object())) allocatable = status->get("capacity");
    std::string ready;
    const models::JsonValue* conds = status ? status->get("conditions") : nullptr;
    if (conds && conds->is_array()) {
        for (const auto& c : conds->items()) {
            if (c.get_string("type", "") == "Ready") ready = c.get_string("status", "");
        }
    }
    uint64_t hash = controller::ReconcileTrigger::kFnvOffsetBasis;
    hash = controller::ReconcileTrigger::hash_json(hash, labels);
    hash = controller::ReconcileTrigger::hash_json(hash, spec);
    hash = controller::ReconcileTrigger::hash_str(hash, ready);
    hash = controller::ReconcileTrigger::hash_str(hash, models::deleting(meta) ? "deleting" : "");
    hash = controller::ReconcileTrigger::hash_str(hash, models::firmware_update_pending(node) ? "updating" : "");
    hash = controller::ReconcileTrigger::hash_json(hash, allocatable);
    hash = controller::ReconcileTrigger::hash_str(hash, ann ? ann->get_string(models::kFreePeripherals) : std::string());
    hash = controller::ReconcileTrigger::hash_str(hash, models::volume_annotation(node, models::kStorageMedium));
    hash = controller::ReconcileTrigger::hash_str(hash, models::volume_annotation(node, models::kStorageCapacity));
    hash = controller::ReconcileTrigger::hash_str(hash, models::volume_annotation(node, models::kStorageFree));
    return models::hash_images(hash, status);
}

class SchedulerImpl : public Scheduler {
public:
    SchedulerImpl(storage::Store& store, SchedulerConfig config)
        : store_(store), config_(config),
          trigger_(store, controller::ReconcileTriggerConfig{config.reconcile_interval_ms, config.resync_interval_ms}) {
        trigger_.watch("/registry/pods/");
        trigger_.watch(models::kClaimPrefix);
        trigger_.watch("/registry/namespaces/");
        trigger_.watch_fields("/registry/nodes/", node_fingerprint);
        // Resource predicates follow the parsed node and placement checks.
        add_predicate(std::make_shared<NodePodCountPredicate>());
        add_predicate(std::make_shared<NodeMemoryPredicate>());
        add_predicate(std::make_shared<NodeCpuPredicate>());
        add_predicate(std::make_shared<NodePSRAMPredicate>());
        add_predicate(std::make_shared<NodePeripheralPredicate>());

        // Register default scorer
        if (config_.strategy == ScoringStrategy::BestFit) {
            add_scorer(std::make_shared<BestFitScorer>(), 1.0f);
        } else {
            add_scorer(std::make_shared<LeastAllocatedScorer>(), 1.0f);
        }
    }

    ~SchedulerImpl() override {
        stop();
    }

    bool start() override {
        if (running_.load()) return true;
        running_.store(true);

        reconcile_thread_ = std::make_unique<osal::Thread>();
        osal::Thread::Config cfg;
        cfg.name = "k32_sched";
        cfg.stack_size = 16384;   // manifest DOM parsing + scoring
        bool started = reconcile_thread_->start([](void* p) {
            auto* self = static_cast<SchedulerImpl*>(p);
            self->run_reconcile_loop();
        }, this, cfg);

        if (!started) {
            running_.store(false);
            return false;
        }
        return true;
    }

    void stop() override {
        if (!running_.load()) return;
        running_.store(false);
        trigger_.interrupt();
        if (reconcile_thread_) {
            reconcile_thread_->join();
            reconcile_thread_.reset();
        }
    }

    bool is_running() const override {
        return running_.load();
    }

    void add_predicate(std::shared_ptr<Predicate> predicate) override {
        osal::LockGuard guard(mutex_);
        predicates_.push_back(std::move(predicate));
    }

    void add_scorer(std::shared_ptr<Scorer> scorer, float weight) override {
        osal::LockGuard guard(mutex_);
        scorers_.emplace_back(std::move(scorer), weight);
    }

    storage::Status create_pod(const std::string& key, std::string& manifest, uint64_t* version, bool bind) override {
        api::EventSpec event;
        storage::Status status;
        {
            osal::LockGuard guard(mutex_);
            if (bind) evaluate_and_bind_manifest(manifest, &event);
            status = store_.put_extended(key, manifest, false, true, 0, version);
        }
        if (status.ok() && bind) record_decision(event);
        return status;
    }

    ScheduleResult schedule_pod_manifest(std::string& in_out_pod_json) override {
        osal::LockGuard guard(mutex_);
        api::EventSpec event;
        auto result = evaluate_and_bind_manifest(in_out_pod_json, &event);
        record_decision(event);
        return result;
    }

    ScheduleResult pick_node(const std::string& pod_json, const std::string& exclude_node) override {
        osal::LockGuard guard(mutex_);
        std::string copy = pod_json;
        return evaluate_and_bind_manifest(copy, nullptr, "", exclude_node);
    }

    ScheduleResult schedule_pod(const std::string& pod_name, const std::string& pod_namespace) override {
        return schedule_key("/registry/pods/" + pod_namespace + "/" + pod_name, nullptr);
    }

    // Lightweight per-pass NodeUsage cache reused across back-to-back binds
    // when no external store mutation occurred between binds and no existing
    // pod in the cluster declares inter-pod anti-affinity.
    struct PassCache {
        bool valid{false};
        bool cluster_has_anti_affinity{false};
        uint64_t store_version{0};
        NodeUsage nodes;
    };

    // Binds the stored pod, or writes why it does not fit when that changed.
    // `read_version` (optional): the pod's version the attempt started from.
    ScheduleResult schedule_key(const std::string& pod_key, uint64_t* read_version, uint64_t observed_version = 0,
                                PassCache* cache = nullptr) {
        std::string pod_json;
        uint64_t version = 0;

        for (int retry = 0; retry < 3; ++retry) {
            ScheduleResult result;
            storage::Status put_s;
            api::EventSpec event;
            ResourceSpec bound_req;
            bool bound_uses_simple_cache = false;
            {
                osal::LockGuard guard(mutex_);
                storage::Status s = store_.get_extended(pod_key, pod_json, &version);
                if (!s.ok()) {
                    return {false, "", "Pod not found in store: " + pod_key};
                }
                // Never rebind a replacement Pod or undo a bind, terminal
                // status or deletion that won the race with this pass.
                if (observed_version && observed_version != version) {
                    if (read_version) *read_version = 0;
                    return {false, "", "Pod changed during scheduling"};
                }
                if (read_version) *read_version = version;
                const std::string stored = pod_json;

                osal::UniqueLock<osal::Mutex> volume_lock;
                if (pod_json.find("persistentVolumeClaim") != std::string::npos)
                    volume_lock = osal::UniqueLock<osal::Mutex>(controller::volume_mutex());
                result = evaluate_and_bind_manifest(pod_json, &event, pod_key, "", cache, &bound_req, &bound_uses_simple_cache);
                // Still unschedulable for the same reasons: nothing to write
                if (!result.scheduled && pod_json == stored) {
                    put_s = storage::Status::Ok();
                } else {
                    // Keep the version the attempt evaluated. Clearing a
                    // vanished node changes the Pod and makes it eligible
                    // for the next pass without waiting for backoff.
                    uint64_t new_ver = 0;
                    put_s = store_.put_extended(pod_key, pod_json, true, true, version, &new_ver);
                    if (cache && cache->valid) {
                        if (put_s.ok() && result.scheduled && bound_uses_simple_cache) {
                            auto it = cache->nodes.find(result.target_node);
                            if (it != cache->nodes.end()) {
                                ResourceSpec& used = it->second.allocated;
                                used.pods++;
                                add_resource(used.memory_bytes, bound_req.memory_bytes);
                                add_resource(used.psram_bytes, bound_req.psram_bytes);
                                add_resource(used.cpu_milli, bound_req.cpu_milli);
                                used.gpio_pins += std::min(bound_req.gpio_pins, UINT32_MAX - used.gpio_pins);
                                used.i2c_buses += std::min(bound_req.i2c_buses, UINT32_MAX - used.i2c_buses);
                                used.uart_ports += std::min(bound_req.uart_ports, UINT32_MAX - used.uart_ports);
                                used.rmt_tx_channels += std::min(bound_req.rmt_tx_channels, UINT32_MAX - used.rmt_tx_channels);
                                used.rmt_rx_channels += std::min(bound_req.rmt_rx_channels, UINT32_MAX - used.rmt_rx_channels);
                                used.adc_channels += std::min(bound_req.adc_channels, UINT32_MAX - used.adc_channels);
                                cache->store_version = new_ver;
                            } else {
                                cache->valid = false;
                            }
                        } else {
                            cache->valid = false;
                        }
                    }
                }
            }

            if (put_s.ok()) {
                record_decision(event);
                // Recording an Event advances store_.current_version() for ephemeral
                // /registry/events/ only; update cache->store_version if the only
                // change was that event, or let next call re-verify via store version.
                if (cache && cache->valid) {
                    const uint64_t after_ev = store_.current_version();
                    if (after_ev == cache->store_version + 1) cache->store_version = after_ev;
                }
                return result;
            }
            if (cache) cache->valid = false;
            if (put_s.code != storage::StatusCode::VersionConflict) {
                return {false, "", "Store error: " + put_s.message};
            }
            osal::Thread::yield();
        }

        return {false, "", "Schedule conflict retries exceeded"};
    }

    void reconcile_cluster() override {
        pass(osal::System::get_uptime_ms(), true);
    }

private:
    // A pod that did not fit when last tried
    struct Attempt {
        uint64_t version{0};   // its resourceVersion then
        uint64_t changes{0};   // changes_ then
        uint64_t next_ms{0};   // when its back-off ends
        uint32_t delay_ms{0};
    };

    // Whether the pod at `key` (resourceVersion `version`) is tried in this
    // pass: never tried, changed since, or past its back-off after a change
    // in the cluster (or at a resync)
    bool attempt_due(const std::string& key, uint64_t version, uint64_t now, bool resync) {
        auto it = attempts_.find(key);
        if (it == attempts_.end() || it->second.version != version) return true;
        const Attempt& a = it->second;
        if (now < a.next_ms) {
            if (changes_ > a.changes) trigger_.wake_at(a.next_ms);
            return false;
        }
        return changes_ > a.changes || resync;
    }

    void pass(uint64_t now, bool resync) {
        controller::finalize_volume_claims(store_);
        // 1. Nodes in the cluster registry
        static const size_t kNodePrefix = std::string("/registry/nodes/").size();
        std::set<std::string> existing_nodes;
        if (!store_.visit("/registry/nodes/", [&existing_nodes](const std::string& key, const std::string&) {
            existing_nodes.insert(key.substr(kNodePrefix));
            return true;
        }).ok()) return;

        // 2. The pods that need a node, found in place: their keys and versions.
        // Fast-filter healthy bound pods and terminal pods via member_view so
        // routine passes don't DOM-parse every running pod under rw_mutex_.
        std::vector<std::pair<std::string, uint64_t>> unplaced;
        bool cluster_has_anti_affinity = false;
        store_.visit_versioned("/registry/pods/", [&](const std::string& key, const std::string& json, uint64_t rv) {
            if (!cluster_has_anti_affinity && json.find("\"podAntiAffinity\"") != std::string::npos) {
                cluster_has_anti_affinity = true;
            }
            const auto status_view = models::member_view(json, "status");
            if (!status_view.empty() && status_view.front() == '{') {
                const auto phase_view = models::member_view(status_view, "phase");
                if (phase_view == "\"Succeeded\"" || phase_view == "\"Failed\"") return true;
            }
            const auto spec_view = models::member_view(json, "spec");
            if (!spec_view.empty() && spec_view.front() == '{') {
                const auto node_view = models::member_view(spec_view, "nodeName");
                std::string_view node_sv;
                if (unquote_plain_string(node_view, node_sv) && !node_sv.empty() && node_sv != "<none>") {
                    if (existing_nodes.count(std::string(node_sv))) return true;
                }
            }

            models::JsonValue doc;
            std::string err;
            if (!models::parse_json(json, doc, err) || !doc.is_object()) return true;

            const models::JsonValue* spec = doc.get("spec");
            std::string assigned_node = spec ? spec->get_string("nodeName", "") : "";
            const models::JsonValue* meta = doc.get("metadata");

            const models::JsonValue* labels = meta ? meta->get("labels") : nullptr;
            // DaemonSet pods belong to their node; the DaemonSet controller
            // removes them when the node goes away
            bool is_daemon = models::has_owner(doc, "DaemonSet") || (labels && labels->get_string("kube32.io/daemonset", "") == "true");
            if (is_daemon && !assigned_node.empty() && assigned_node != "<none>") return true;
            if (models::deleting(meta)) return true;
            const auto* status = doc.get("status");
            const std::string phase = status ? status->get_string("phase", "") : "";
            if (phase == "Succeeded" || phase == "Failed") return true;

            // Unbound (new, or evicted by NodeLifecycleController), or bound to a
            // node deleted from /registry/nodes/: evict and re-schedule. A bound
            // pod stays Pending until its kubelet starts it; it is not re-evaluated.
            const bool unbound = assigned_node.empty() || assigned_node == "<none>";
            if (!unbound && existing_nodes.count(assigned_node)) return true;
            unplaced.emplace_back(key, rv ? rv : resource_version_of(doc));
            return true;
        });

        PassCache cache;
        cache.cluster_has_anti_affinity = cluster_has_anti_affinity;
        PassCache* cache_ptr = (unplaced.size() > 1 && !cluster_has_anti_affinity) ? &cache : nullptr;
        std::set<std::string> waiting;   // pods tried and still unbound
        for (const auto& [key, pod_version] : unplaced) {
            osal::Thread::yield();
            if (!attempt_due(key, pod_version, now, resync)) {
                waiting.insert(key);
                continue;
            }
            uint64_t version = 0;
            const ScheduleResult r = schedule_key(key, &version, pod_version, cache_ptr);
            if (r.scheduled || version == 0) continue;
            Attempt& a = attempts_[key];
            a.delay_ms = a.delay_ms ? std::min(a.delay_ms * 2, config_.backoff_max_ms) : config_.backoff_initial_ms;
            a.version = version;
            a.changes = changes_;
            a.next_ms = now + a.delay_ms;
            waiting.insert(key);
        }
        // Pods bound or gone since
        for (auto it = attempts_.begin(); it != attempts_.end();) {
            it = waiting.count(it->first) ? std::next(it) : attempts_.erase(it);
        }
    }

    void run_reconcile_loop() {
        while (running_.load()) {
            // An allocation failure while parsing objects must not take the
            // node down; the next pass retries once memory is back.
            try {
                const uint32_t why = trigger_.due(osal::System::get_uptime_ms());
                if (why & controller::ReconcileTrigger::kChange) ++changes_;
                if (why) pass(osal::System::get_uptime_ms(), (why & controller::ReconcileTrigger::kResync) != 0);
            } catch (const std::exception& e) {
                std::printf("[SCHED] reconcile skipped: %s\n", e.what());
            }
            trigger_.wait(osal::System::get_uptime_ms(), config_.resync_interval_ms);
        }
    }

    void record_decision(const api::EventSpec& event) {
        if (event.reason.empty()) return;
        try {
            events_.record(event);
        } catch (const std::bad_alloc&) {
            // A best-effort Event must not turn a successful write into a
            // failed create as observed by a client or workload controller.
        }
    }

    // Without an event this is a preview. Build the Event here, then let
    // the caller publish it only after a successful store operation.
    ScheduleResult evaluate_and_bind_manifest(std::string& in_out_pod_json, api::EventSpec* event,
                                              const std::string& exclude_pod_key = "", const std::string& exclude_node = "",
                                              PassCache* cache = nullptr, ResourceSpec* out_pod_req = nullptr,
                                              bool* out_cacheable = nullptr) {
        if (out_cacheable) *out_cacheable = false;
        models::JsonValue pod_doc;
        std::string err;
        if (!models::parse_json(in_out_pod_json, pod_doc, err) || !pod_doc.is_object()) {
            return {false, "", "Invalid pod manifest"};
        }
        if (models::deleting(pod_doc.get("metadata"))) return {false, "", "Pod is terminating"};

        // Deleting a Node object does not fence the board. Keep its
        // ordinal reserved until the old kubelet acknowledges a stop.
        if (!exclude_pod_key.empty() && models::has_owner(pod_doc, "StatefulSet")) {
            const auto* spec = pod_doc.get("spec");
            const auto board = spec ? spec->get_string("nodeName") : "";
            if (!board.empty() && board != "<none>") {
                std::string raw;
                if (models::pod_ready_condition(pod_doc) &&
                    store_.get("/registry/nodes/" + board, raw).code == storage::StatusCode::NotFound &&
                    models::withdraw_pod_readiness(pod_doc, osal::System::get_unix_time_ms(), "The assigned Node was removed"))
                    in_out_pod_json = pod_doc.to_string();
                return {false, "", "StatefulSet Pod is still bound to " + board};
            }
        }

        // A Pod can precede the first board that reports its image.
        // Re-evaluate overhead on subsequent scheduling attempts.
        if (!exclude_pod_key.empty() && models::required_image(pod_doc).required())
            controller::set_admitted_overhead(store_, pod_doc);
        const auto* pod_spec = pod_doc.get("spec");
        const auto image = models::required_image(pod_doc);
        std::unique_ptr<controller::LocalVolume> volume;
        if (pod_spec && pod_spec->get("volumes")) {
            // Insert a managed consumer before reserving its volume. A
            // failed create or an admission preview must have no side effects.
            if (event && exclude_pod_key.empty()) {
                models::PodVolume source;
                if (models::parse_volume(*pod_spec, source).empty() && source.managed())
                    return {false, "", "waiting for volume binding"};
            }
            volume = std::make_unique<controller::LocalVolume>(store_, pod_doc, exclude_pod_key);
        }

        PeripheralRequest peripheral_request;
        ResourceSpec pod_req = pod_resource_requests(pod_doc, peripheral_request);
        if (out_pod_req) *out_pod_req = pod_req;
        // A hardware-following pod fits only nodes with its current need;
        // kube32.io/prefer-nodes ranks the nodes that fit any pod
        const uint32_t need = models::follows_hardware(pod_doc) ? models::pod_needs(pod_doc) : 0;
        const bool prefers = in_out_pod_json.find(models::kAnnotationPreferNodes) != std::string::npos;

        // Check whether this pod is unbound (no existing node binding to exclude)
        // and eligible to reuse the per-pass NodeUsage cache.
        const std::string prev_node = pod_spec ? pod_spec->get_string("nodeName", "") : "";
        const bool pod_unbound = prev_node.empty() || prev_node == "<none>";
        const bool want_cache = cache && event && pod_unbound && !volume && peripheral_request.empty();

        // Keep names, revisions and usage across the Pod pass. A full set
        // of Node documents can exhaust a 2 MiB board's remaining heap.
        constexpr char prefix[] = "/registry/nodes/";
        NodeUsage local_nodes;
        NodeUsage* nodes_ptr = &local_nodes;
        uint64_t current_ver = 0;
        bool cache_hit = false;
        if (want_cache && !cache->cluster_has_anti_affinity) {
            current_ver = store_.current_version();
            if (cache->valid && cache->store_version == current_ver) {
                // Only reuse cached NodeUsage when incoming Pod has no topology rules
                // and no existing Pod in the cluster has podAntiAffinity.
                Topology probe_topo(pod_doc, cache->nodes.size());
                if (probe_topo.empty()) {
                    nodes_ptr = &cache->nodes;
                    cache_hit = true;
                }
            }
        }
        NodeUsage& nodes = *nodes_ptr;
        std::unique_ptr<Topology> topo_holder;
        if (cache_hit) {
            topo_holder = std::make_unique<Topology>(pod_doc, nodes.size());
        } else {
            if (want_cache) {
                cache->valid = false;
                cache->nodes.clear();
            }
            store_.visit_versioned(prefix, [&](const std::string& key, const std::string& json, uint64_t version) {
                const size_t index = nodes.size();
                auto& usage = nodes[key.substr(sizeof(prefix) - 1)];
                if (!version || !peripheral_request.empty()) {
                    models::JsonValue doc;
                    if (models::parse_json(json, doc, err)) {
                        if (!version) version = resource_version_of(doc);
                        if (!peripheral_request.empty()) usage.hardware = std::make_unique<BoardPeripherals>(doc, peripheral_request);
                    }
                }
                usage.version = version;
                usage.index = index;
                return true;
            });
            topo_holder = std::make_unique<Topology>(pod_doc, nodes.size());
            if (!topo_holder->load_namespaces(store_)) return {false, "", "could not read Namespace labels for Pod affinity"};
            account_pods(store_, nodes, exclude_pod_key, topo_holder.get(), event ? nullptr : pod_doc.get("metadata"));
            if (want_cache && !cache->cluster_has_anti_affinity && topo_holder->empty()) {
                // Populate lightweight cache (only ResourceSpec + version + index, no hardware/JSON).
                cache->nodes.clear();
                for (const auto& [name, usage] : nodes) {
                    auto& dst = cache->nodes[name];
                    dst.version = usage.version;
                    dst.allocated = usage.allocated;
                    dst.index = usage.index;
                }
                cache->store_version = store_.current_version();
                cache->valid = true;
            }
        }
        Topology& topology = *topo_holder;
        if (out_cacheable) *out_cacheable = want_cache && !cache->cluster_has_anti_affinity && topology.empty();

        // Score one node at a time outside the store lock. Reuse its parsed
        // fields for all built-in filters. Map order breaks ties by name.
        std::string winner;
        int best_rank = 0;
        int64_t best_score = 0;
        auto consider = [&](const std::string& name, int priority, int64_t score) {
            if (winner.empty() || priority > best_rank || (priority == best_rank && score > best_score)) {
                best_rank = priority;
                winner = name;
                best_score = score;
            }
        };
        struct Candidate {
            const std::string* name;
            size_t index;
            int priority;
            int64_t score;
        };
        std::vector<Candidate> candidates;
        if (!topology.empty()) candidates.reserve(nodes.size());
        std::map<std::string, size_t> reasons;
        for (const auto& [name, usage] : nodes) {
            std::string n_json;
            models::JsonValue n_doc;
            if (!store_.get(prefix + name, n_json).ok() || !models::parse_json(n_json, n_doc, err) ||
                !n_doc.get("metadata") || n_doc.get("metadata")->get_string("name") != name) {
                ++reasons["node(s) could not be read"];
                continue;
            }
            if (models::deleting(n_doc.get("metadata"))) {
                ++reasons["node(s) are terminating"];
                continue;
            }
            std::string reason;
            const bool selected = matches_selector(pod_doc, n_doc, reason);
            const auto taints = pod_spec ? models::match_taints(*pod_spec, n_doc) : models::TaintMatch{};
            // Inclusion in a topology's distribution is independent of
            // feasibility (a full board still contributes to the skew).
            if (!topology.empty()) topology.group(usage.index, n_doc, selected, !taints.blocking);
            if (name == exclude_node) { ++reasons["node(s) were the node the pod leaves"]; continue; }
            if (!schedulable(n_doc, pod_spec, reason) || !matches_pin(pod_doc, name, reason) || !selected) {
                ++reasons[reason];
                continue;
            }
            if (const auto* t = taints.blocking) {
                ++reasons["node(s) had untolerated taint {" + t->get_string("key") + ": " + t->get_string("value") + "}"];
                continue;
            }
            const auto available = models::match_image(image, n_doc);
            if (available == models::ImageMatch::Missing) {
                ++reasons["node(s) lack embedded image " + std::string(image.name) +
                          (image.pinned() ? " at requested digest" : "")];
                continue;
            }
            if (volume && !volume->fits(n_doc, name, reason)) {
                ++reasons[reason];
                continue;
            }
            if (!peripheral_request.empty() && (!usage.hardware || !usage.hardware->fits(peripheral_request, reason))) {
                ++reasons[reason.empty() ? "node(s) could not report peripherals" : reason];
                continue;
            }
            const ResourceSpec node_alloc = node_allocatable(n_doc);
            const ResourceSpec& node_used = usage.allocated;
            bool passes = true;
            for (const auto& pred : predicates_) {
                if (!pred->evaluate(in_out_pod_json, n_json, pod_req, node_alloc, node_used, reason)) {
                    ++reasons[reason.empty() ? std::string(pred->name()) : reason];
                    passes = false;
                    break;
                }
            }
            if (!passes) continue;
            if (const uint32_t missing = need ? need & ~models::node_devices(n_doc) : 0) {
                ++reasons["Insufficient " + models::devices_text(missing & (0u - missing))];
                continue;
            }

            const int rank = prefers ? models::preferred_rank(pod_doc, n_doc) : -1;
            // Keep an explicit board preference ahead of the sum of any
            // number of soft affinity and taint rules.
            // Prefer a known match over a legacy node with no inventory
            // within the same requested board preference.
            const int priority = (rank < 0 ? 0 : 64 - std::min(rank, 63)) * 2 +
                                 (available == models::ImageMatch::Available);
            int64_t score = (pod_spec ? models::node_affinity_score(*pod_spec, n_doc) : 0) - 100LL * taints.avoid;
            for (const auto& [scorer, weight] : scorers_) {
                score += static_cast<int64_t>(scorer->score(in_out_pod_json, n_json, pod_req, node_alloc, node_used) * weight);
            }
            if (topology.empty()) consider(name, priority, score);
            else candidates.push_back({&name, usage.index, priority, score});
        }
        if (!candidates.empty()) {
            topology.finish();
            for (auto& c : candidates) {
                std::string reason;
                if (topology.evaluate(c.index, c.score, reason)) consider(*c.name, c.priority, c.score);
                else ++reasons[reason];
            }
        }

        if (event && volume && !winner.empty() && !volume->bind(store_, winner, pod_doc)) {
            winner.clear();
            reasons.clear();
            reasons["node(s) could not commit the volume binding"] = nodes.size();
        }
        if (winner.empty()) {
            // Unschedulable. The message has kube-scheduler's shape: one count
            // per reason, sorted ("0/2 nodes are available: 1 Insufficient
            // memory, 1 node(s) didn't match Pod's node affinity/selector.").
            std::string message;
            if (nodes.empty()) {
                message = "no nodes available to schedule pods";
            } else {
                std::vector<std::string> parts;
                for (const auto& r : reasons) parts.push_back(std::to_string(r.second) + " " + r.first);
                std::sort(parts.begin(), parts.end());
                message = "0/" + std::to_string(nodes.size()) + " nodes are available: ";
                for (size_t k = 0; k < parts.size(); ++k) message += (k ? ", " : "") + parts[k];
                message += ".";
            }
            if (!event) return {false, "", message};
            models::JsonValue* spec = pod_doc.get_mut("spec");
            if (spec) spec->set("nodeName", models::jstr(""));

            models::JsonValue* status_val = pod_doc.get_mut("status");
            if (!status_val || !status_val->is_object()) {
                models::JsonValue new_status(models::JsonType::Object);
                pod_doc.set("status", std::move(new_status));
                status_val = pod_doc.get_mut("status");
            }

            status_val->set("phase", models::jstr("Pending"));

            models::JsonValue* conds_arr = status_val->get_mut("conditions");
            if (!conds_arr || !conds_arr->is_array()) {
                models::JsonValue new_conds(models::JsonType::Array);
                status_val->set("conditions", std::move(new_conds));
                conds_arr = status_val->get_mut("conditions");
            }

            models::JsonValue cond_item(models::JsonType::Object);
            cond_item.set("type", models::jstr("PodScheduled"));
            cond_item.set("status", models::jstr("False"));
            cond_item.set("reason", models::jstr("Unschedulable"));
            cond_item.set("message", models::jstr(message));

            bool found_sched = false;
            for (auto& c : conds_arr->mutable_items()) {
                if (c.is_object() && c.get_string("type", "") == "PodScheduled") {
                    c = std::move(cond_item);
                    found_sched = true;
                    break;
                }
            }
            if (!found_sched) {
                conds_arr->mutable_items().push_back(std::move(cond_item));
            }

            in_out_pod_json = pod_doc.to_string();
            {
                auto& ev = *event;
                const models::JsonValue* pmeta = pod_doc.get("metadata");
                ev.involved.kind = "Pod";
                ev.involved.name = pmeta ? pmeta->get_string("name", "") : "";
                ev.involved.namespace_name = pmeta ? pmeta->get_string("namespace", "default") : "default";
                ev.involved.uid = pmeta ? pmeta->get_string("uid", "") : "";
                ev.reason = "FailedScheduling";
                ev.message = message;
                ev.warning = true;
                ev.component = "default-scheduler";
            }
            return {false, "", message};
        }

        if (!event) return {true, winner, ""};

        // Mutate spec.nodeName
        models::JsonValue* spec = pod_doc.get_mut("spec");
        if (spec) {
            spec->set("nodeName", models::jstr(winner));
        }

        // Status after binding: Pending with PodScheduled=True. Phase, IPs,
        // start time and container states are reported by the kubelet once
        // the workload actually runs; nothing is claimed before then.
        models::JsonValue status_val;
        const models::JsonValue* prev_status = pod_doc.get("status");
        if (prev_status && prev_status->is_object()) status_val = *prev_status;
        else status_val.reset(models::JsonType::Object);
        status_val.set("phase", models::jstr("Pending"));
        status_val.remove("reason");
        status_val.remove("message");

        models::JsonValue conds_arr(models::JsonType::Array);
        {
            models::JsonValue c(models::JsonType::Object);
            c.set("type", models::jstr("PodScheduled"));
            c.set("status", models::jstr("True"));
            std::string now = models::now_rfc3339();
            if (!now.empty()) c.set("lastTransitionTime", models::jstr(now));
            conds_arr.mutable_items().push_back(std::move(c));
        }
        status_val.set("conditions", std::move(conds_arr));
        status_val.remove("containerStatuses");

        {
            auto& ev = *event;
            const models::JsonValue* pmeta = pod_doc.get("metadata");
            std::string pname = pmeta ? pmeta->get_string("name", "") : "";
            std::string pns = pmeta ? pmeta->get_string("namespace", "default") : "default";
            ev.involved.kind = "Pod";
            ev.involved.name = pname;
            ev.involved.namespace_name = pns;
            ev.involved.uid = pmeta ? pmeta->get_string("uid", "") : "";
            ev.reason = "Scheduled";
            ev.message = "Successfully assigned " + pns + "/" + pname + " to " + winner;
            ev.component = "default-scheduler";
        }

        pod_doc.set("status", std::move(status_val));
        in_out_pod_json = pod_doc.to_string();

        return {true, winner, ""};
    }

    storage::Store& store_;
    SchedulerConfig config_;
    api::EventRecorder events_{store_, 64};
    osal::Mutex mutex_;
    std::vector<std::shared_ptr<Predicate>> predicates_;
    std::vector<std::pair<std::shared_ptr<Scorer>, float>> scorers_;
    std::unique_ptr<osal::Thread> reconcile_thread_;
    std::atomic<bool> running_{false};
    controller::ReconcileTrigger trigger_;
    std::map<std::string, Attempt> attempts_;   // unbound pods that did not fit (loop thread)
    uint64_t changes_{0};                       // passes a change made due (loop thread)
};

std::unique_ptr<Scheduler> create_scheduler(storage::Store& store, SchedulerConfig config) {
    return std::make_unique<SchedulerImpl>(store, config);
}

} // namespace kube32::scheduler
