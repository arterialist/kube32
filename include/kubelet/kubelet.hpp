#pragma once

#include "kubelet/node_status_reporter.hpp"
#include "kubelet/kube_api_client.hpp"
#include "kubelet/metrics_provider.hpp"
#include "kubelet/firmware_agent.hpp"
#include "runtime/wasm_runtime.hpp"
#include "net/network_policy.hpp"
#include "osal/thread.hpp"
#include "osal/mutex.hpp"
#include "osal/condition_variable.hpp"
#include "osal/sha256.hpp"

#include <algorithm>
#include <string>
#include <functional>
#include <vector>
#include <map>
#include <memory>
#include <atomic>
#include <cstdint>

namespace kube32::kubelet {

class ContainerProbes;

enum class PodExecutionPhase {
    Pending,
    ContainerCreating,
    Running,
    CrashLoopBackOff,
    CreateContainerConfigError,   // env references could not be resolved; retried after next_restart_allowed_ms
    InsufficientMemory,           // the node cannot give the pod its memory now; retried after next_restart_allowed_ms
    BusInUse,                     // its I2C bus is claimed the other way (whole or shared); retried after next_restart_allowed_ms
    VolumeInUse,                  // waiting for the previous exclusive mount to close
    Terminating,
    Completed,
    Failed
};

struct LocalPodRecord {
    std::string uid;
    std::string name;
    std::string namespace_name;
    std::string container_name;
    std::string image;
    osal::Sha256::Digest image_digest{};
    bool has_image_digest{false};
    PodExecutionPhase execution_phase{PodExecutionPhase::Pending};
    std::string restart_policy{"Always"};    // spec.restartPolicy
    uint32_t restart_count{0};               // containers restarted so far (status restartCount)
    uint32_t crash_streak{0};                // restarts since the container last ran 10 minutes
    uint64_t started_at_ms{0};
    std::string started_at;                  // state.running.startedAt of the running container ("" without a wall clock)
    bool start_time_set{false};              // the pod's status.startTime is written
    uint64_t next_restart_allowed_ms{0};     // end of the CrashLoopBackOff delay, or of the wait before a config retry
    bool restart_due{false};                 // a container exited and the next start is a restart
    // Last terminated container, reported as lastState after a restart
    bool has_last_state{false};
    int32_t last_exit_code{0};
    std::string last_reason;
    std::string last_message;
    std::string last_started_at;
    std::string last_finished_at;
    std::string last_error_message;
    std::string pod_ip;
    uint32_t memory_limit_bytes{64 * 1024};
    uint32_t cpu_request_milli{0};
    // What admission estimated the container needs, when it waits for memory:
    // a retry is only attempted once that much room exists
    uint32_t memory_need_bytes{0};
    uint64_t last_wait_log_ms{0};            // when a retry that still had no room was last logged
    // Module loads that failed for memory in a row, and whether smaller pods
    // were already stopped once to let this one load (repack_pool)
    uint8_t load_failures{0};
    bool repacked{false};
    uint64_t requested_gpio_mask{0};
    uint32_t listed_pass{0};                 // the last pod sync pass whose list held this pod
    // Log shipping and metrics rate state
    uint64_t shipped_log_seq{0};
    uint64_t log_instance_start_seq{0};      // runtime log lines up to this seq were written before the last (re)start
    bool has_cpu_sample{false};
    uint64_t last_cpu_busy_us{0};
    uint64_t last_cpu_wall_us{0};
    bool frozen{false};                      // reported not Ready while frozen for a checkpoint
    bool running_status_synced{false};       // API server acknowledged phase=Running for this container
    uint64_t generation{0};                  // bumped on pod replacement/restart to guard unlocked HTTP write-back
    std::shared_ptr<ContainerProbes> probes;
    std::string exit_patch;                  // retained until acknowledged or restarted
    std::string restored_from;               // the Checkpoint the container started from
};

struct KubeletConfig {
    std::string node_name;                 // DNS-1123 label, unique in the cluster
    std::string api_server_host{"127.0.0.1"};
    uint16_t api_server_port{6443};
    std::string api_token;                 // bearer token for the API server, empty when it has none
    net::TlsPeer::Ptr api_tls;              // immutable trust settings, also used after reconnect
    size_t api_max_body{0};                // largest API response kept in memory (0: no limit)
    // Labels the node sets on its Node object besides kubernetes.io/hostname,
    // kubernetes.io/arch, kubernetes.io/os and the role label (for example
    // kube32.io/board).
    std::map<std::string, std::string> node_labels;
    // Labels the node finds on itself (attached hardware), read before
    // registering and every node_label_refresh_ms after; changes are patched
    // onto the Node: new and changed labels set, vanished ones removed
    std::function<std::map<std::string, std::string>()> node_label_source;
    uint32_t node_label_refresh_ms{10000};
    // Key prefix of the labels node_label_source owns: when the Node outlived
    // this kubelet (a reboot), its labels with the prefix that are no longer
    // found are removed
    std::string node_label_prefix;
    // Annotations the node finds on itself (what I2C discovery identified),
    // read right after node_label_source; changes are patched onto the Node
    std::function<std::map<std::string, std::string>()> node_annotation_source;
    // Annotations set once on the Node besides those (kube32.io/interp-mops)
    std::map<std::string, std::string> node_annotations;
    std::string node_ip{"127.0.0.1"};
    // Port of this node's kubelet endpoint (the pod HTTP server: node storage
    // through the API server's node proxy), 0 when the node runs none
    uint16_t kubelet_port{0};
    std::shared_ptr<osal::TlsServer> kubelet_tls;
    std::function<std::string()> node_ip_provider;   // re-read before registering/heartbeating (DHCP may arrive late)
    bool control_plane{false};
    
    // Cadence intervals in milliseconds
    uint32_t sync_frequency_ms{1000};
    uint32_t heartbeat_interval_ms{5000};
    uint32_t pod_status_frequency_ms{2000};
    uint32_t memory_pressure_threshold_bytes{24576}; // 24 KiB DRAM threshold
    // The node reports Ready only while the pod sync loop keeps completing:
    // NotReady once the last completed pass is older than this.
    uint32_t sync_stall_threshold_ms{60000};
    // Restart back-off (restartPolicy Always/OnFailure): initial delay,
    // doubled per consecutive restart up to the maximum, as in Kubernetes.
    uint32_t restart_backoff_initial_ms{10000};
    uint32_t restart_backoff_max_ms{300000};
    // A pod the node has no memory for yet waits (Pending, InsufficientMemory)
    // and is admitted again after this long
    uint32_t memory_retry_ms{5000};
    // Pods the kubelet admits at once (Kubernetes' maxPods), the Node's
    // capacity and allocatable pods. A pod beyond it fails with OutOfpods.
    // 64: the pods the runtime keeps a memory account for on a board
    // (kube32_pod_account_open), so that every pod's figures are its own.
    // Memory fills a board long before.
    uint32_t max_pods{64};
    // Pods a sync pass starts at most (0: all that are due). Each start holds
    // the pod's manifest and its parsed form until the pass ends; on a board
    // without PSRAM one at a time keeps that peak small, the rest start on
    // the next passes, which follow at once.
    uint32_t max_starts_per_sync{0};
    // Workers enforce NetworkPolicy egress on their pods' calls with this
    // view (null: none kept here). Each pod sync records the labels of the
    // node's pods and loads the policies of a namespace new to the node;
    // every network_policy_refresh_ms the policies of all its namespaces are
    // listed again.
    std::shared_ptr<net::NodeNetworkPolicies> network_policies;
    uint32_t network_policy_refresh_ms{5000};
    // The node's firmware slots: with them the kubelet takes part in firmware
    // rollouts (kubelet/firmware_agent.hpp; firmware.node_name is filled in)
    std::shared_ptr<hal::FirmwareSlots> firmware_slots;
    FirmwareAgentConfig firmware;

    // Task & concurrency configuration
    size_t task_stack_size{65536};
    bool task_stack_in_psram{false};
    uint32_t task_priority{5};
    int core_affinity{1}; // Core 1
};

class Kubelet {
public:
    Kubelet(const KubeletConfig& config,
            runtime::Runtime& runtime,
            std::unique_ptr<KubeApiClient> api_client = nullptr);
    ~Kubelet();

    // Lifecycle
    bool init();
    bool start();
    void stop();
    // The next loop pass lists the node's pods at once, not after
    // sync_frequency_ms: the control plane bound or deleted one of them
    void request_sync() {
        {
            osal::LockGuard guard(wake_mutex_);
            sync_due_.store(true);
        }
        sync_cv_.notify_one();
    }
    bool is_running() const { return running_.load(); }

    // Core reconciler loops (invoked sequentially by the main task loop)
    void reconcile_node_registration();
    void refresh_node_ip(bool publish = true);
    bool node_address_reported_{false};   // status.addresses written since start
    void refresh_node_labels();
    void drop_stale_node_labels();
    NodeHeartbeat report_heartbeat();
    void sync_assigned_pods();
    void monitor_and_report_pod_statuses(bool probes_only = false);
    // Writes each change of a hardware-following pod's need (k32_need) to
    // its Pod's annotation kube32.io/needs; one that fails is tried again
    // a second later
    void record_pod_needs();
    bool patch_status(const std::string& ns, const std::string& name, const std::string& uid, std::string patch);
    void handle_pod_completion(LocalPodRecord& rec, const runtime::ContainerStatus& cs);

    // Query local state
    const KubeletConfig& config() const { return config_; }
    std::vector<std::string> get_active_pod_keys() const;
    bool get_pod_record(const std::string& pod_key, LocalPodRecord& out_record) const;
    // Uptime of the last pod sync pass that listed pods from the API server, 0 before the first
    uint64_t last_sync_ok_ms() const { return last_sync_ok_ms_.load(); }
    // Recovery of the network and TX heap needs evidence of reachability.
    // Node readiness still requires a complete Pod list.
    uint64_t last_api_ok_ms() const { return std::max(last_sync_ok_ms(), last_contact_ms_.load()); }
    // The API server moved: requests from now on go to host:port. Pods keep
    // running; only a container created later gets the new address in its
    // environment. False when the kubelet's client has one fixed server.
    bool set_api_server(const std::string& host, uint16_t port);

    // Ships new log records of every local pod to the API server (called from
    // the status loop; public for tests).
    void ship_pod_logs();
    // Measures node and pod usage and pushes the sample (called with the heartbeat).
    void push_metrics_sample();
    void set_metrics_provider(std::unique_ptr<MetricsProvider> provider) { metrics_ = std::move(provider); }
    // Null without firmware slots
    FirmwareAgent* firmware() const { return firmware_.get(); }

private:
    static void task_entry(void* arg);
    static void heartbeat_entry(void* arg);
    void run_loop();
    void run_heartbeat_loop();

    // Fills the Ready condition from the health of the pod sync loop.
    void fill_ready_condition(NodeTelemetry& t) const;
    void fill_firmware_condition(NodeTelemetry& t) const;
    // Condition times: lastHeartbeatTime now, lastTransitionTime when each
    // condition's status last changed. `memory_pressure` is null where the
    // MemoryPressure condition is not posted (registration).
    void time_conditions(NodeTelemetry& t, const bool* memory_pressure);

    // Pod lifecycle actions. `previous` carries restart state when the pod
    // is being restarted after a back-off.
    bool deploy_and_start_pod(const models::KubePod& pod, const std::string& manifest_json, const LocalPodRecord* previous = nullptr);
    // deploy_and_start_pod, with running out of memory half way turned into
    // waiting for memory
    void start_pod_guarded(const models::KubePod& pod, const std::string& manifest_json, const LocalPodRecord* previous);
    // The container ended (exit, trap or failed start): restart it after a
    // back-off when restartPolicy asks for it, otherwise report the pod
    // Succeeded or Failed. Releases the container either way.
    void handle_container_exit(const std::string& pod_key, LocalPodRecord& rec, int32_t exit_code,
                               const std::string& reason, const std::string& message);
    bool terminate_pod(const std::string& pod_key);
    void handle_pod_failure(LocalPodRecord& rec, const runtime::ContainerStatus& cs);
    void handle_pod_failure(LocalPodRecord& rec, const std::string& exit_msg, int32_t exit_code = 137, const std::string& reason = "ContainerFailed");
    void record_pod_event(const LocalPodRecord& rec, const char* reason, const std::string& message, bool warning);
    struct PendingPodIo {
        std::string pod_key;
        std::string ns;
        std::string name;
        std::string uid;
        uint64_t generation{0};
        // Status patch
        bool is_running_patch{false};
        bool send_start_time{false};
        bool is_exit_patch{false};
        std::string patch;
        // Optional event
        bool has_event{false};
        const char* event_reason{nullptr};
        std::string event_message;
        bool event_warning{false};
        // Optional log batch
        bool has_logs{false};
        std::string log_body;
        uint64_t log_last_seq{0};
    };
    void build_running_patch(const LocalPodRecord& rec, std::string& out_patch, bool& out_send_start_time) const;
    void publish_running(LocalPodRecord& rec);
    void check_running(const std::string& key, LocalPodRecord& rec, bool probes_only, std::vector<PendingPodIo>* pending = nullptr);
    void publish_exit(LocalPodRecord& rec, std::string patch);
    void retry_exit(LocalPodRecord& rec);
    void flush_pending_pod_io(std::vector<PendingPodIo>& pending);
    void wake_heartbeat();
    // The pod cannot start for lack of memory now: it stays Pending with the
    // reason in its container status and is admitted again after
    // memory_retry_ms. Status and Event go out when it starts waiting.
    bool wait_for_memory(const std::string& pod_key, LocalPodRecord& rec, const std::string& why, const LocalPodRecord* previous);
    bool wait_for_module_memory(const std::string& pod_key, LocalPodRecord& rec, const std::string& why, const LocalPodRecord* previous,
                                bool restarting);
    // The same wait for `phase` (InsufficientMemory, BusInUse), reported with `reason`
    bool wait_for(const std::string& pod_key, LocalPodRecord& rec, PodExecutionPhase phase, const char* reason, const std::string& why,
                  const LocalPodRecord* previous);
    // Patches node_annotation_source's annotations onto the Node when they
    // changed or were not sent since the node registered
    void patch_node_annotations();
    // Check the board's own capacity even for pre-bound Pods (state_mutex_ held).
    bool admit_pod(const models::KubePod& pod);
    void repack_pool(uint64_t now_ms);
    void ship_pod_logs_locked(const std::string& pod_key, LocalPodRecord& rec);
    bool build_pod_logs_batch(const std::string& pod_key, const LocalPodRecord& rec, std::string& out_body, uint64_t& out_last_seq) const;
    // Lists the NetworkPolicies of the namespaces new to config_.network_policies,
    // and of all of them once the refresh interval passed
    void refresh_network_policies(uint64_t now_ms);

    KubeletConfig config_;
    runtime::Runtime& runtime_;
    std::unique_ptr<KubeApiClient> api_client_;
    std::unique_ptr<NodeStatusReporter> status_reporter_;
    std::unique_ptr<MetricsProvider> metrics_;
    std::unique_ptr<FirmwareAgent> firmware_;
    uint64_t log_epoch_{0};               // identifies this kubelet's process lifetime to the mirror
    bool has_node_sample_{false};
    NodeResourceSample last_node_sample_;

    std::unique_ptr<osal::Thread> worker_thread_;
    std::unique_ptr<osal::Thread> heartbeat_thread_;
    mutable osal::Mutex state_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> registered_{false};

    // Tracking timers
    uint64_t last_heartbeat_ms_{0};
    uint64_t last_sync_ms_{0};
    uint64_t last_status_report_ms_{0};
    uint64_t next_probe_ms_{UINT64_MAX};
    uint64_t last_label_refresh_ms_{0};
    uint64_t need_retry_ms_{0};   // a need that could not be recorded is tried again from then
    std::map<std::string, std::string> found_labels_;   // from node_label_source, as on the Node
    std::map<std::string, std::string> found_annotations_;   // from node_annotation_source
    bool annotations_sent_{false};                          // found_annotations_ are on the Node
    std::atomic<uint64_t> last_contact_ms_{0};     // successful registration, lease or heartbeat
    // The status each posted condition has and the uptime it took it on;
    // status -1 before the first post. Registration and heartbeats run on
    // two threads: condition_mutex_.
    struct ConditionClock {
        int8_t status{-1};
        uint64_t since_ms{0};
    };
    osal::Mutex condition_mutex_;
    ConditionClock ready_clock_;
    ConditionClock memory_pressure_clock_;
    ConditionClock firmware_clock_;
    // The Node object is written here, allocated at start while the heap is
    // whole: re-registering must work when the heap is fragmented
    size_t registration_bytes_{0};
    std::unique_ptr<char[]> registration_buf_;
    std::atomic<uint64_t> last_sync_ok_ms_{0};     // end of the last pod sync pass that listed pods
    // config_.api_server_host and api_server_port change in set_api_server
    // while containers are created on the worker thread
    osal::Mutex api_server_mutex_;
    osal::Mutex wake_mutex_;
    osal::ConditionVariable sync_cv_;
    osal::ConditionVariable heartbeat_cv_;
    std::atomic<bool> heartbeat_due_{false};       // send the next heartbeat without waiting
    std::atomic<bool> sync_due_{false};            // list the node's pods without waiting (request_sync)

    // Local state map: key = namespace/name (looked up by view)
    std::map<std::string, LocalPodRecord, std::less<>> active_pods_;
    uint64_t pod_generation_{1};
    uint32_t sync_pass_{0};
    uint64_t last_policy_refresh_ms_{0};
};

// A worker without PSRAM whose kubelet has had no answer from the API server
// for kStallRestartMs while the largest free block of its internal heap is
// under kStallLargestBlock restarts: a Wi-Fi driver that has stopped sending
// holds every TX buffer, and the node stays NotReady even while the control
// plane's HELLOs still arrive. A restart brings the heap back whole and the
// kubelet starts its pods again. A control plane that is away leaves the
// heap as it is and causes no restart. `since_ms` is when the kubelet started.
constexpr uint64_t kStallRestartMs = 90000;
constexpr size_t kStallLargestBlock = 12 * 1024;
inline bool stalled_on_heap(uint64_t now_ms, uint64_t last_ok_ms, uint64_t since_ms, size_t largest_block) {
    const uint64_t ref = last_ok_ms > since_ms ? last_ok_ms : since_ms;
    return now_ms > ref && now_ms - ref > kStallRestartMs && largest_block < kStallLargestBlock;
}

} // namespace kube32::kubelet
