#include "kubelet/kubelet.hpp"
#include "runtime/image_registry.hpp"
#include "kubelet/node_status_reporter.hpp"
#include "kubelet/kube_api_client.hpp"
#include "runtime/wasm_runtime.hpp"
#include "hal/capability_firewall.hpp"
#include "runtime/pod_log.hpp"
#include <iostream>
#include <cassert>
#include "osal/system.hpp"
#include "api/version_info.hpp"
#include "api/metrics_registry.hpp"
#include <thread>

using namespace kube32::kubelet;
using namespace kube32::models;

class MockKubeClient : public KubeApiClient {
public:
    bool registered{false};
    bool node_patched{false};
    std::string last_node_patch;
    std::string metrics_sample;
    bool push_metrics(const std::string&, std::string_view sample) override {
        metrics_sample.assign(sample);
        return true;
    }
    std::vector<std::pair<KubePod, std::string>> mock_pods;
    std::string last_pod_status_patch;
    int rejected_status_writes{0};
    size_t status_writes{0};
    std::string finalized_uid;
    int register_count{0};
    NodeHeartbeat heartbeat{NodeHeartbeat::Accepted};
    bool complete_list{true};

    bool for_each_node_pod(kube32::mem::FunctionRef<void(const PodListEntry&)> visit) override {
        return KubeApiClient::for_each_node_pod(visit) && complete_list;
    }

    bool register_node(std::string_view node_json, bool& out_conflict) override {
        (void)node_json;
        register_count++;
        registered = true;
        out_conflict = false;
        return true;
    }

    bool patch_node_status(const std::string& node_name, std::string_view patch_json) override {
        (void)node_name;
        node_patched = true;
        last_node_patch = patch_json;
        return true;
    }
    NodeHeartbeat patch_node_heartbeat(const std::string& node, std::string_view patch) override {
        if (heartbeat == NodeHeartbeat::Accepted) patch_node_status(node, patch);
        return heartbeat;
    }

    bool list_pods(std::vector<KubePod>& out_pods) override {
        for (const auto& p : mock_pods) {
            out_pods.push_back(p.first);
        }
        return true;
    }

    bool list_pods_raw(std::vector<std::pair<KubePod, std::string>>& out_pods_with_manifest) override {
        out_pods_with_manifest = mock_pods;
        return true;
    }

    bool patch_pod_status(const std::string& ns, const std::string& name, const std::string& status_patch_json) override {
        (void)ns;
        (void)name;
        last_pod_status_patch = status_patch_json;
        ++status_writes;
        if (rejected_status_writes > 0) {
            --rejected_status_writes;
            return false;
        }
        return true;
    }

    bool delete_pod(const std::string&, const std::string&, const std::string& uid) override {
        finalized_uid = uid;
        return true;
    }

    std::string shipped_logs;
    int log_attempts{0};
    bool accept_logs{true};
    bool push_pod_logs(const std::string&, const std::string&, const std::string& ndjson) override {
        ++log_attempts;
        if (!accept_logs) return false;
        shipped_logs += ndjson;
        return true;
    }
};

void test_node_status_reporter() {
    NodeStatusReporter reporter("esp32-node-test", "192.168.4.2");
    NodeTelemetry t = reporter.collect_telemetry();
    // Host figures: the machine's memory and cores, no PSRAM
    assert(t.total_heap_bytes > 0 && t.free_heap_bytes > 0 && t.memory_capacity_bytes > 0 && t.memory_allocatable_bytes > 0);
    assert(t.cpu_cores == std::thread::hardware_concurrency());
    assert(t.total_psram_bytes == 0);
    {
        std::string host_reg = reporter.build_registration_json(t);
        assert(host_reg.find("psram") == std::string::npos);   // no PSRAM: not advertised
        assert(host_reg.find("\"cpu\":\"" + std::to_string(t.cpu_cores) + "\"") != std::string::npos);
        assert(host_reg.find("\"kubernetes.io/arch\":\"xtensa\"") == std::string::npos);
        // Architecture and OS as Kubernetes names them, as labels and in nodeInfo
#if defined(__aarch64__) || defined(__arm64__)
        const std::string arch = "arm64";
#elif defined(__x86_64__)
        const std::string arch = "amd64";
#else
        const std::string arch = kube32::api::build_info().arch;
#endif
#if defined(__APPLE__)
        const std::string os = "darwin";
#elif defined(__linux__)
        const std::string os = "linux";
#else
        const std::string os = kube32::api::build_info().os;
#endif
        for (const std::string& reg : {host_reg, reporter.build_registration_json(t, true)}) {
            assert(reg.find("\"kubernetes.io/arch\":\"" + arch + "\"") != std::string::npos);
            assert(reg.find("\"kubernetes.io/os\":\"" + os + "\"") != std::string::npos);
            assert(reg.find("\"architecture\":\"" + arch + "\"") != std::string::npos);
            assert(reg.find("\"operatingSystem\":\"" + os + "\"") != std::string::npos);
        }
        // Heartbeats leave the labels as registration set them
        assert(reporter.build_heartbeat_patch_json(t, false).find("\"labels\"") == std::string::npos);
    }
    t.memory_capacity_bytes = 320 * 1024;

    std::string reg = reporter.build_registration_json(t);
    assert(reg.find("\"kind\":\"Node\"") != std::string::npos);
    assert(reg.find("esp32-node-test") != std::string::npos);
    assert(reg.find("192.168.4.2") != std::string::npos);
    assert(reg.find("\"Ready\"") != std::string::npos);
    assert(reg.find("320Ki") != std::string::npos);

    std::string patch_ok = reporter.build_heartbeat_patch_json(t, false);
    assert(patch_ok.find("KubeletHasSufficientMemory") != std::string::npos);

    std::string patch_pressure = reporter.build_heartbeat_patch_json(t, true);
    assert(patch_pressure.find("KubeletHasMemoryPressure") != std::string::npos);

    // Dynamic telemetry propagation assertions
    NodeTelemetry dynamic_t = t;
    dynamic_t.allocatable_gpio_count = 11;
    dynamic_t.memory_allocatable_bytes = 180 * 1024;
    dynamic_t.allocatable_i2c_count = 1;

    std::string reg_dyn = reporter.build_registration_json(dynamic_t);
    assert(reg_dyn.find("\"esp32.io/gpio\":\"11\"") != std::string::npos);
    assert(reg_dyn.find("\"esp.io/gpio\":\"11\"") != std::string::npos);
    assert(reg_dyn.find("\"memory\":\"180Ki\"") != std::string::npos);
    assert(reg_dyn.find("\"esp32.io/i2c\":\"1\"") != std::string::npos);

    std::string patch_dyn = reporter.build_heartbeat_patch_json(dynamic_t, false);
    assert(patch_dyn.find("\"esp32.io/gpio\":\"11\"") != std::string::npos);
    assert(patch_dyn.find("\"esp.io/gpio\":\"11\"") != std::string::npos);
    assert(patch_dyn.find("\"memory\":\"180Ki\"") != std::string::npos);
    assert(patch_dyn.find("\"esp32.io/i2c\":\"1\"") != std::string::npos);

    // CapabilityFirewall live integration with collect_telemetry(): capacity
    // is what the board profile lets pods claim
    kube32::hal::CapabilityFirewall::instance().reset();
    NodeTelemetry t_fresh = reporter.collect_telemetry();
    const uint32_t safe_pins = static_cast<uint32_t>(__builtin_popcountll(kube32::hal::KUBE32_SAFE_GPIO_MASK));
    assert(safe_pins == 33);   // 45 ESP32-S3 pads minus 12 reserved on every board
    assert(t_fresh.total_gpio_count == safe_pins);
    assert(t_fresh.allocatable_gpio_count == safe_pins);
    assert(t_fresh.total_adc_count == 10 && t_fresh.total_i2c_count == 2);

    // Register pod requesting 3 GPIOs
    std::string pod_manifest = R"({
        "spec": {
            "containers": [{
                "name": "c",
                "resources": { "requests": { "esp32.io/gpio": "3" } }
            }]
        }
    })";
    std::string fw_err;
    assert(kube32::hal::CapabilityFirewall::instance().register_pod("test-gpio-pod", pod_manifest, fw_err));

    NodeTelemetry t_allocated = reporter.collect_telemetry();
    assert(t_allocated.allocatable_gpio_count == safe_pins - 3);

    std::string patch_allocated = reporter.build_heartbeat_patch_json(t_allocated, false);
    assert(patch_allocated.find("\"esp32.io/gpio\":\"" + std::to_string(safe_pins - 3) + "\"") != std::string::npos);

    kube32::hal::CapabilityFirewall::instance().unregister_pod("test-gpio-pod");
    NodeTelemetry t_cleared = reporter.collect_telemetry();
    assert(t_cleared.allocatable_gpio_count == safe_pins);

    // A Cardputer-style profile: on-board pins and buses without a driver
    // leave the node's capacity. GPIO 2-9 also take ADC1 channels 1-8.
    kube32::hal::BoardProfile prof;
    prof.name = "test-board";
    prof.reserved_gpio_mask = 0x3FCULL | (1ULL << 35);   // GPIO 2-9 and 35
    prof.i2c_bus_mask = 0;
    kube32::hal::CapabilityFirewall::instance().set_board_profile(prof);
    NodeTelemetry t_board = reporter.collect_telemetry();
    assert(t_board.total_gpio_count == safe_pins - 9);
    assert(t_board.total_adc_count == 2);       // channels 0 (GPIO 1) and 9 (GPIO 10)
    assert(t_board.total_i2c_count == 0);
    std::string reg_board = reporter.build_registration_json(t_board);
    assert(reg_board.find("esp32.io/i2c") == std::string::npos);   // no driver: not advertised
    assert(reg_board.find("\"esp32.io/adc\":\"2\"") != std::string::npos);
    kube32::hal::CapabilityFirewall::instance().reset();

    std::cout << "[PASS] test_node_status_reporter" << std::endl;
}

void test_kubelet_mock_registration_and_heartbeat() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    cfg.node_ip = "127.0.0.1";

    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();

    Kubelet kubelet(cfg, *wasm_rt, std::move(mock_client));

    kubelet.reconcile_node_registration();
    assert(client_ref->registered);
    assert(client_ref->register_count == 1);

    // Ready follows the pod sync loop: NotReady until a pass completes
    kubelet.report_heartbeat();
    assert(client_ref->node_patched);
    assert(kubelet.last_api_ok_ms() > 0);
    assert(kubelet.last_sync_ok_ms() == 0);
    assert(client_ref->last_node_patch.find("{\"type\":\"Ready\",\"status\":\"False\",\"reason\":\"KubeletNotReady\"") != std::string::npos);
    kubelet.sync_assigned_pods();
    kubelet.report_heartbeat();
    assert(client_ref->last_node_patch.find("{\"type\":\"Ready\",\"status\":\"True\",\"reason\":\"KubeletReady\"") != std::string::npos);

    // Missing replies cannot prove object loss. Re-register exactly once
    // after an explicit 404, including after a partition.
    client_ref->heartbeat = NodeHeartbeat::Unavailable;
    for (int i = 0; i < 6; ++i) {
        assert(kubelet.report_heartbeat() == NodeHeartbeat::Unavailable);
        kubelet.reconcile_node_registration();
    }
    assert(client_ref->register_count == 1);
    client_ref->heartbeat = NodeHeartbeat::Missing;
    assert(kubelet.report_heartbeat() == NodeHeartbeat::Missing);
    client_ref->heartbeat = NodeHeartbeat::Accepted;
    kubelet.reconcile_node_registration();
    kubelet.reconcile_node_registration();
    assert(client_ref->register_count == 2);
    std::cout << "[PASS] test_kubelet_mock_registration_and_heartbeat" << std::endl;
}

void test_kubelet_differential_pod_sync() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";

    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();

    // Prepare simulated pod assigned to this node
    KubePod pod;
    pod.name = "sensor-app";
    pod.namespace_name = "default";
    pod.node_name = "test-node-01";
    pod.status = "Pending";

    std::string manifest = R"({
        "metadata": { "name": "sensor-app", "namespace": "default" },
        "spec": {
            "nodeName": "test-node-01",
            "containers": [{ "name": "reader", "image": "wasm://sensor" }]
        }
    })";

    client_ref->mock_pods.emplace_back(pod, manifest);

    Kubelet kubelet(cfg, *wasm_rt, std::move(mock_client));

    // First sync tick: pod addition
    kubelet.sync_assigned_pods();

    auto active = kubelet.get_active_pod_keys();
    assert(active.size() == 1);
    assert(active[0] == "default/sensor-app");

    LocalPodRecord rec;
    assert(kubelet.get_pod_record("default/sensor-app", rec));
    assert(rec.execution_phase == PodExecutionPhase::Running);
    assert(client_ref->last_pod_status_patch.find("\"phase\":\"Running\"") != std::string::npos);

    // Second sync tick: pod deleted from cluster
    client_ref->mock_pods.clear();
    kubelet.sync_assigned_pods();

    active = kubelet.get_active_pod_keys();
    assert(active.empty());

    std::cout << "[PASS] test_kubelet_differential_pod_sync" << std::endl;
}

// max_starts_per_sync: a board without PSRAM starts one pod per pass, the
// others on the next passes
void test_kubelet_starts_per_sync() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    cfg.max_starts_per_sync = 1;
    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();
    for (const char* name : {"a", "b", "c"}) {
        KubePod pod;
        pod.name = name;
        pod.namespace_name = "default";
        pod.node_name = "test-node-01";
        client_ref->mock_pods.emplace_back(pod, std::string(R"({"metadata":{"name":")") + name +
            R"(","namespace":"default"},"spec":{"nodeName":"test-node-01","containers":[{"name":"c","image":"wasm://sensor"}]}})");
    }
    Kubelet kubelet(cfg, *wasm_rt, std::move(mock_client));
    for (size_t pass = 1; pass <= 3; ++pass) {
        kubelet.sync_assigned_pods();
        assert(kubelet.get_active_pod_keys().size() == pass);
    }
    kubelet.sync_assigned_pods();
    assert(kubelet.get_active_pod_keys().size() == 3);
    client_ref->mock_pods.clear();
    kubelet.sync_assigned_pods();
    assert(kubelet.get_active_pod_keys().empty());
    std::cout << "[PASS] test_kubelet_starts_per_sync" << std::endl;
}

// The pod is deleted and created again under the same name before this node
// saw the deletion: the old container stops and the new pod starts
void test_kubelet_recreated_pod_replaces_old() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();
    auto manifest = [](const std::string& uid) {
        return R"({"metadata":{"name":"sensor-app","namespace":"default","uid":")" + uid + R"("},
                   "spec":{"nodeName":"test-node-01","containers":[{"name":"reader","image":"wasm://sensor"}]}})";
    };
    client_ref->mock_pods.emplace_back(parse_pod_manifest(manifest("uid-old")), manifest("uid-old"));
    Kubelet kubelet(cfg, *wasm_rt, std::move(mock_client));
    kubelet.sync_assigned_pods();
    LocalPodRecord rec;
    assert(kubelet.get_pod_record("default/sensor-app", rec) && rec.uid == "uid-old" && rec.execution_phase == PodExecutionPhase::Running);
    assert(client_ref->last_pod_status_patch.find(R"("uid":"uid-old")") != std::string::npos);

    client_ref->mock_pods.clear();
    client_ref->mock_pods.emplace_back(parse_pod_manifest(manifest("uid-new")), manifest("uid-new"));
    client_ref->last_pod_status_patch.clear();
    kubelet.sync_assigned_pods();
    assert(kubelet.get_pod_record("default/sensor-app", rec) && rec.uid == "uid-new" && rec.execution_phase == PodExecutionPhase::Running);
    assert(rec.restart_count == 0);
    assert(client_ref->last_pod_status_patch.find("\"phase\":\"Running\"") != std::string::npos);
    assert(client_ref->last_pod_status_patch.find(R"("uid":"uid-new")") != std::string::npos);
    client_ref->mock_pods.front().first.deletion_timestamp = "2026-10-05T09:12:50Z";
    kubelet.sync_assigned_pods();
    assert(client_ref->finalized_uid == "uid-new");
    assert(!kubelet.get_pod_record("default/sensor-app", rec));
    std::cout << "[PASS] test_kubelet_recreated_pod_replaces_old" << std::endl;
}

// A node that restarted has no record of its pods: the restart count goes on
// from the pod's status, a container that ran before is restarted (counted),
// startTime stays, and lastState says what is known of the last container
void test_kubelet_restart_history_after_node_restart() {
    auto start = [](const std::string& name, const std::string& status) {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        auto wasm_rt = kube32::runtime::create_wasm_runtime();
        auto client = std::make_unique<MockKubeClient>();
        MockKubeClient* c = client.get();
        const std::string manifest = R"({"metadata":{"name":")" + name + R"(","namespace":"default","uid":"u-)" + name + R"("},
            "spec":{"nodeName":"test-node-01","containers":[{"name":"reader","image":"wasm://sensor"}]},"status":)" + status + "}";
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
        Kubelet k(cfg, *wasm_rt, std::move(client));
        k.sync_assigned_pods();
        LocalPodRecord rec;
        assert(k.get_pod_record("default/" + name, rec) && rec.execution_phase == PodExecutionPhase::Running);
        const std::string patch = c->last_pod_status_patch;
        k.sync_assigned_pods();
        return patch;
    };

    // Running when the node went down: a restart, and the container the node
    // stopped is the last state, as Kubernetes reports a container it lost
    std::string p = start("was-running", R"({"phase":"Running","startTime":"2026-11-01T08:00:00Z","containerStatuses":[{"name":"reader",
        "ready":true,"started":true,"restartCount":2,"state":{"running":{"startedAt":"2026-11-01T09:00:00Z"}},
        "lastState":{"terminated":{"exitCode":1,"reason":"Error"}}}]})");
    std::cout << "[restart history] " << p << std::endl;
    assert(p.find("\"restartCount\":3") != std::string::npos);
    assert(p.find("startTime") == std::string::npos);   // kept as it is
    assert(p.find("\"lastState\":{\"terminated\":{\"exitCode\":137,\"reason\":\"ContainerStatusUnknown\"") != std::string::npos);
    assert(p.find("\"startedAt\":\"2026-11-01T09:00:00Z\"") != std::string::npos);

    // Crash looping: the restart that was due happens, the last state stays
    p = start("crash-looping", R"({"phase":"Running","startTime":"2026-11-01T08:00:00Z","containerStatuses":[{"name":"reader",
        "ready":false,"restartCount":1,"state":{"waiting":{"reason":"CrashLoopBackOff"}},
        "lastState":{"terminated":{"exitCode":3,"reason":"Error","finishedAt":"2026-11-01T09:30:00Z"}}}]})");
    assert(p.find("\"restartCount\":2") != std::string::npos && p.find("startTime") == std::string::npos);
    assert(p.find("\"lastState\":{\"terminated\":{\"exitCode\":3,\"reason\":\"Error\",\"finishedAt\":\"2026-11-01T09:30:00Z\"}}") != std::string::npos);

    // Never started (it waited for memory): the first start, not a restart
    p = start("never-ran", R"({"phase":"Pending","containerStatuses":[{"name":"reader","ready":false,"restartCount":0,
        "state":{"waiting":{"reason":"InsufficientMemory"}}}]})");
    assert(p.find("\"restartCount\":0") != std::string::npos && p.find("lastState") == std::string::npos);
    assert(p.find("\"startTime\"") != std::string::npos);
    std::cout << "[PASS] test_kubelet_restart_history_after_node_restart" << std::endl;
}

// max_pods: the node runs that many pods at once; one more fails with
// OutOfpods, as the Kubernetes kubelet rejects a pod past maxPods, and is
// not tried again
void test_kubelet_max_pods() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    cfg.max_pods = 3;
    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto client = std::make_unique<MockKubeClient>();
    MockKubeClient* c = client.get();
    for (const char* name : {"a", "b", "c", "d"}) {
        const std::string manifest = std::string(R"({"metadata":{"name":")") + name +
            R"(","namespace":"default"},"spec":{"nodeName":"test-node-01","containers":[{"name":"c","image":"wasm://sensor"}]}})";
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
    }
    Kubelet k(cfg, *wasm_rt, std::move(client));
    k.sync_assigned_pods();
    LocalPodRecord rec;
    assert(k.get_pod_record("default/c", rec) && rec.execution_phase == PodExecutionPhase::Running);
    assert(k.get_pod_record("default/d", rec) && rec.execution_phase == PodExecutionPhase::Failed);
    const std::string p = c->last_pod_status_patch;
    std::cout << "[max pods] " << p << std::endl;
    assert(p.find("\"reason\":\"OutOfpods\"") != std::string::npos);
    assert(p.find("used: 3, capacity: 3") != std::string::npos);
    c->last_pod_status_patch.clear();
    k.sync_assigned_pods();
    assert(c->last_pod_status_patch.empty());   // rejected once
    assert(k.get_pod_record("default/d", rec) && rec.execution_phase == PodExecutionPhase::Failed);
    std::cout << "[PASS] test_kubelet_max_pods" << std::endl;
}

void test_kubelet_cpu_admission() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    auto rt = kube32::runtime::create_wasm_runtime();
    auto client = std::make_unique<MockKubeClient>();
    auto* c = client.get();
    const auto cores = std::thread::hardware_concurrency();
    auto add = [&](const std::string& name, const std::string& cpu) {
        const auto manifest = R"({"metadata":{"name":")" + name +
            R"(","namespace":"default"},"spec":{"nodeName":"test-node-01","containers":[{"name":"c",)"
            R"("image":"wasm://sensor","resources":{"limits":{"cpu":")" + cpu + R"("}}}]}})";
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
    };
    Kubelet k(cfg, *rt, std::move(client));
    LocalPodRecord rec;
    if (cores) {
        add("full", std::to_string(cores));
        k.sync_assigned_pods();
        assert(k.get_pod_record("default/full", rec) && rec.execution_phase == PodExecutionPhase::Running);
        assert(rec.cpu_request_milli == cores * 1000);
    }
    add("extra", "1m");
    k.sync_assigned_pods();
    assert(k.get_pod_record("default/extra", rec) && rec.execution_phase == PodExecutionPhase::Failed);
    assert(c->last_pod_status_patch.find("OutOfcpu") != std::string::npos);
    c->mock_pods.clear();
    if (cores) {
        add("replacement", "500m");
        k.sync_assigned_pods();
        assert(k.get_pod_record("default/replacement", rec) && rec.execution_phase == PodExecutionPhase::Running);
        assert(rec.cpu_request_milli == 500);
    }
}

void test_kubelet_releases_stale_before_admission() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    cfg.max_pods = 1;
    cfg.max_starts_per_sync = 1;
    auto rt = kube32::runtime::create_wasm_runtime();
    auto client = std::make_unique<MockKubeClient>();
    auto* c = client.get();
    Kubelet k(cfg, *rt, std::move(client));
    auto add = [&](const std::string& name, const std::string& uid) {
        const auto json = R"({"metadata":{"name":")" + name + R"(","uid":")" + uid + R"(","namespace":"default"},
            "spec":{"nodeName":"test-node-01","containers":[{"name":"c","image":"wasm://sensor"}]}})";
        c->mock_pods.emplace_back(parse_pod_manifest(json), json);
    };
    LocalPodRecord rec;
    add("sensor", "original");
    k.sync_assigned_pods();
    assert(k.get_pod_record("default/sensor", rec) && rec.execution_phase == PodExecutionPhase::Running);
    c->mock_pods.clear();
    add("new", "arrival");
    c->complete_list = false;  // The last chunk was lost after the new Pod.
    k.sync_assigned_pods();
    assert(k.get_pod_record("default/sensor", rec) && !k.get_pod_record("default/new", rec));
    c->complete_list = true;
    k.sync_assigned_pods();
    assert(!k.get_pod_record("default/sensor", rec));
    assert(k.get_pod_record("default/new", rec) && rec.execution_phase == PodExecutionPhase::Running);
    // The old UID must release the slot even if its successor is last in
    // the list and this board can only start one Pod per sync.
    c->mock_pods.clear();
    add("first", "one");
    add("new", "replacement");
    k.sync_assigned_pods();
    assert(!k.get_pod_record("default/new", rec));
    assert(k.get_pod_record("default/first", rec) && rec.execution_phase == PodExecutionPhase::Running);
    c->mock_pods.clear();
    add("first", "finished");
    c->mock_pods.front().first.phase = "Succeeded";
    k.sync_assigned_pods();
    assert(k.get_active_pod_keys().empty());
    std::cout << "[PASS] test_kubelet_releases_stale_before_admission" << std::endl;
}

void test_kubelet_thread_lifecycle() {
    KubeletConfig cfg;
    cfg.node_name = "thread-node-01";

    auto wasm_rt = kube32::runtime::create_wasm_runtime();
    auto mock_client = std::make_unique<MockKubeClient>();

    Kubelet kubelet(cfg, *wasm_rt, std::move(mock_client));
    assert(kubelet.start());
    assert(kubelet.is_running());

    kube32::osal::Thread::sleep_ms(150);

    kubelet.stop();
    assert(!kubelet.is_running());

    std::cout << "[PASS] test_kubelet_thread_lifecycle" << std::endl;
}

// Mock Runtime with controllable ContainerStatus for deterministic trap verification
class MockControlledRuntime : public kube32::runtime::Runtime {
public:
    kube32::runtime::ContainerStatus mock_status;
    std::string deployed_pod_id;
    std::string init_line;
    bool was_started{false};
    int deploy_count{0};
    int terminate_count{0};

    bool deploy_workload(const std::string& pod_id, const uint8_t* wasm_bytes, size_t len, uint32_t memory_limit_bytes) override {
        (void)wasm_bytes; (void)len; (void)memory_limit_bytes;
        deployed_pod_id = pod_id;
        deploy_count++;
        mock_status = kube32::runtime::ContainerStatus{};
        mock_status.phase = kube32::runtime::ContainerPhase::Running;
        return true;
    }
    bool start(const std::string& pod_id) override {
        if (!init_line.empty()) kube32::runtime::PodLogStore::runtime().append(pod_id, init_line);
        was_started = true;
        return true;
    }
    bool pause(const std::string& pod_id) override { (void)pod_id; return true; }
    bool terminate(const std::string& pod_id) override { (void)pod_id; terminate_count++; return true; }
    kube32::runtime::ContainerStatus get_status(const std::string& pod_id) override {
        (void)pod_id;
        return mock_status;
    }
};

void test_metrics_full_node() {
    struct Meter final : MetricsProvider {
        uint64_t busy{100}, wall{1000};
        bool sample_node(NodeResourceSample& out) override {
            out.has_cpu = true;
            out.cpu_busy_us = busy;
            out.cpu_wall_us = wall;
            return true;
        }
        bool sample_pod(const std::string&, kube32::runtime::Runtime&, PodResourceSample& out) override {
            out.has_cpu = out.has_memory = true;
            out.cpu_busy_us = busy;
            out.memory_bytes = 16000;
            return true;
        }
    };
    KubeletConfig cfg;
    cfg.node_name = "full";
    MockControlledRuntime rt;
    auto client = std::make_unique<MockKubeClient>();
    auto* c = client.get();
    for (unsigned i = 0; i < cfg.max_pods; ++i) {
        const auto index = std::to_string(i);
        const auto manifest = R"({"metadata":{"name":"sample-)" + index + R"(","uid":"uid-)" + index +
            R"(","namespace":"default"},"spec":{"nodeName":"full","containers":[{"name":"c","image":"wasm://sensor"}]}})";
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
    }
    Kubelet k(cfg, rt, std::move(client));
    auto meter = std::make_unique<Meter>();
    auto* clock = meter.get();
    k.set_metrics_provider(std::move(meter));
    k.sync_assigned_pods();
    assert(rt.deploy_count == 64);
    kube32::api::MetricsRegistry registry;
    kube32::api::PodUsageSample p;
    kube32::api::NodeUsageSample n;
    std::string err;
    auto report = [&] {
        c->metrics_sample.clear();
        k.push_metrics_sample();
        assert(c->metrics_sample.size() > 1536);
        assert(registry.ingest(c->metrics_sample, err));
        assert(registry.node("full", n) && registry.pods("").size() == cfg.max_pods);
        assert(registry.pod("default", "sample-63", p) && p.verified && p.uid == "uid-63");
        assert(p.containers.size() == 1 && p.containers[0].memory_bytes == 16000);
    };
    report();
    assert(!n.has_cpu && !p.containers[0].has_cpu);
    kube32::osal::Thread::sleep_ms(5);
    clock->wall += 120000000000ULL;
    clock->busy += 60000000000ULL;
    report();
    assert(n.has_cpu && n.cpu_nanocores == 500000000);
    assert(p.containers[0].has_cpu && p.window_ms > 0 && p.window_ms < n.window_ms);
    // Counter resets are missing data until a new baseline is available.
    clock->wall += 5000000;
    clock->busy = 10;
    report();
    assert(!n.has_cpu && !p.containers[0].has_cpu);
    c->mock_pods.clear();
    k.sync_assigned_pods();
    k.push_metrics_sample();
    assert(registry.ingest(c->metrics_sample, err) && registry.pods("").empty());
}

void test_kubelet_capability_admission_rejection() {
    kube32::hal::CapabilityFirewall::instance().reset();

    KubeletConfig cfg;
    cfg.node_name = "test-node-01";

    MockControlledRuntime mock_rt;
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();

    // Pod requesting reserved Octal Flash/PSRAM pin GPIO 28
    KubePod pod;
    pod.name = "bad-hardware-pod";
    pod.namespace_name = "default";
    pod.node_name = "test-node-01";
    pod.status = "Pending";

    std::string bad_manifest = R"({
        "metadata": { "name": "bad-hardware-pod", "namespace": "default" },
        "spec": {
            "nodeName": "test-node-01",
            "containers": [{
                "name": "attacker",
                "image": "wasm://gpio",
                "resources": { "requests": { "esp32.io/gpio-28": "1" } }
            }]
        }
    })";

    client_ref->mock_pods.emplace_back(pod, bad_manifest);

    Kubelet kubelet(cfg, mock_rt, std::move(mock_client));
    kubelet.sync_assigned_pods();

    LocalPodRecord rec;
    assert(kubelet.get_pod_record("default/bad-hardware-pod", rec));
    assert(rec.execution_phase == PodExecutionPhase::Failed);
    assert(rec.last_error_message.find("Capability Admission Rejected") != std::string::npos);
    assert(rec.last_error_message.find("reserved or unsafe") != std::string::npos);

    // Verify status patch sent to API server
    assert(client_ref->last_pod_status_patch.find("\"phase\":\"Failed\"") != std::string::npos);
    assert(client_ref->last_pod_status_patch.find("\"reason\":\"CapabilityAdmissionFailed\"") != std::string::npos);

    // Verify runtime workload was NOT deployed or started
    assert(!mock_rt.was_started);
    assert(mock_rt.deployed_pod_id.empty());

    kube32::hal::CapabilityFirewall::instance().reset();
    std::cout << "[PASS] test_kubelet_capability_admission_rejection" << std::endl;
}

void test_kubelet_dynamic_trap_status_reporting() {
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";

    MockControlledRuntime mock_rt;
    auto mock_client = std::make_unique<MockKubeClient>();
    MockKubeClient* client_ref = mock_client.get();

    KubePod pod;
    pod.name = "trap-app";
    pod.namespace_name = "default";
    pod.node_name = "test-node-01";
    pod.status = "Pending";

    std::string manifest = R"({
        "metadata": { "name": "trap-app", "namespace": "default" },
        "spec": {
            "nodeName": "test-node-01",
            "containers": [{ "name": "worker", "image": "wasm://trap" }]
        }
    })";

    client_ref->mock_pods.emplace_back(pod, manifest);

    Kubelet kubelet(cfg, mock_rt, std::move(mock_client));
    kubelet.sync_assigned_pods();

    // 1. Division by Zero (exitCode 136)
    mock_rt.mock_status.phase = kube32::runtime::ContainerPhase::Failed;
    mock_rt.mock_status.exit_code = 136;
    mock_rt.mock_status.termination_reason = "Error";
    mock_rt.mock_status.exit_message = "wasm trap: integer divide by zero";

    kubelet.monitor_and_report_pod_statuses();
    assert(client_ref->last_pod_status_patch.find("\"exitCode\":136") != std::string::npos);
    assert(client_ref->last_pod_status_patch.find("\"reason\":\"Error\"") != std::string::npos);
    assert(client_ref->last_pod_status_patch.find("wasm trap: integer divide by zero") != std::string::npos);

    // 2. Unreachable Executed (exitCode 134)
    KubePod pod2;
    pod2.name = "trap-app-2";
    pod2.namespace_name = "default";
    pod2.node_name = "test-node-01";
    pod2.status = "Pending";

    std::string manifest2 = R"({
        "metadata": { "name": "trap-app-2", "namespace": "default" },
        "spec": {
            "nodeName": "test-node-01",
            "containers": [{ "name": "worker", "image": "wasm://trap2" }]
        }
    })";

    client_ref->mock_pods.clear();
    client_ref->mock_pods.emplace_back(pod2, manifest2);
    kubelet.sync_assigned_pods();

    mock_rt.mock_status.phase = kube32::runtime::ContainerPhase::Failed;
    mock_rt.mock_status.exit_code = 134;
    mock_rt.mock_status.termination_reason = "Error";
    mock_rt.mock_status.exit_message = "wasm trap: unreachable";

    kubelet.monitor_and_report_pod_statuses();
    assert(client_ref->last_pod_status_patch.find("\"exitCode\":134") != std::string::npos);
    assert(client_ref->last_pod_status_patch.find("\"reason\":\"Error\"") != std::string::npos);

    std::cout << "[PASS] test_kubelet_dynamic_trap_status_reporting" << std::endl;
}

// restartPolicy: Never reports the exit code and stops; OnFailure restarts
// failures after a doubling back-off and completes on exit 0; Always
// restarts whatever the exit code. Containers are released when they end.
static std::string pod_manifest_with_policy(const std::string& name, const std::string& policy) {
    return "{\"metadata\":{\"name\":\"" + name + "\",\"namespace\":\"default\",\"uid\":\"u-" + name + "\"},"
           "\"spec\":{\"nodeName\":\"test-node-01\",\"restartPolicy\":\"" + policy + "\","
           "\"containers\":[{\"name\":\"main\",\"image\":\"wasm://app\"}]}}";
}

void test_kubelet_init_logs() {
    for (bool online : {true, false}) {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        rt.init_line = "sensor initialized";
        auto client = std::make_unique<MockKubeClient>();
        auto* c = client.get();
        c->accept_logs = online;
        const auto manifest = pod_manifest_with_policy(online ? "sensor" : "queued", "Always");
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        assert(c->log_attempts == 1);
        assert(c->last_pod_status_patch.find(R"("type":"Ready","status":"True")") != std::string::npos);
        assert(c->shipped_logs.empty() == !online);
        c->accept_logs = true;
        k.monitor_and_report_pod_statuses();
        k.ship_pod_logs();
        assert(c->log_attempts == (online ? 1 : 2));
        assert(c->shipped_logs.find(rt.init_line) != std::string::npos);
        assert(rt.deploy_count == 1);
    }
}

void test_kubelet_rechecks_readiness() {
    using kube32::runtime::ContainerPhase;
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    MockControlledRuntime rt;
    auto client = std::make_unique<MockKubeClient>();
    MockKubeClient* c = client.get();
    std::string manifest = pod_manifest_with_policy("recheck", "Always");
    c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
    Kubelet k(cfg, rt, std::move(client));
    k.sync_assigned_pods();
    k.monitor_and_report_pod_statuses();
    c->last_pod_status_patch.clear();

    manifest.pop_back();
    manifest += R"(,"status":{"phase":"Running","conditions":[{"type":"Ready","status":"False","reason":"NodeNotReady"}]}})";
    c->mock_pods.front() = {parse_pod_manifest(manifest), manifest};
    k.sync_assigned_pods();
    rt.mock_status.phase = ContainerPhase::Paused;
    k.monitor_and_report_pod_statuses();
    assert(c->last_pod_status_patch.empty());
    rt.mock_status.phase = ContainerPhase::Terminated;
    rt.mock_status.exit_message = "Pod not found";
    k.monitor_and_report_pod_statuses();
    assert(c->last_pod_status_patch.empty());
    rt.mock_status.phase = ContainerPhase::Running;
    rt.mock_status.exit_message.clear();
    k.monitor_and_report_pod_statuses();
    assert(c->last_pod_status_patch.find(R"("type":"Ready","status":"True")") != std::string::npos);
    assert(rt.deploy_count == 1);
}

void test_kubelet_retries_terminal_status() {
    for (int code : {0, 3}) {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        auto* c = client.get();
        const auto manifest = pod_manifest_with_policy("sample", "Never");
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        rt.mock_status.phase = kube32::runtime::ContainerPhase::Terminated;
        rt.mock_status.exit_code = code;
        rt.mock_status.exit_message = "entry point returned " + std::to_string(code);
        c->rejected_status_writes = 2;
        k.monitor_and_report_pod_statuses();
        const auto result = c->last_pod_status_patch;
        const auto writes = c->status_writes;
        assert(result.find(R"("uid":"u-sample")") != std::string::npos);
        assert(result.find(code ? R"("phase":"Failed")" : R"("phase":"Succeeded")") != std::string::npos);
        for (int i = 0; i < 3; ++i) {
            k.sync_assigned_pods();
            k.monitor_and_report_pod_statuses();
            assert(c->last_pod_status_patch == result);
        }
        assert(c->status_writes == writes + 2);
        assert(rt.deploy_count == 1 && rt.terminate_count == 1);
    }
    for (bool replace : {false, true}) {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        auto* c = client.get();
        auto manifest = pod_manifest_with_policy("sample", "Never");
        c->mock_pods.emplace_back(parse_pod_manifest(manifest), manifest);
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        rt.mock_status.phase = kube32::runtime::ContainerPhase::Terminated;
        rt.mock_status.exit_code = 0;
        rt.mock_status.exit_message = "entry point returned 0";
        c->rejected_status_writes = 1;
        k.monitor_and_report_pod_statuses();
        const auto writes = c->status_writes;
        if (replace) {
            manifest.replace(manifest.find("u-sample"), 8, "new-uid");
            rt.mock_status.phase = kube32::runtime::ContainerPhase::Running;
        } else {
            manifest.pop_back();
            manifest += R"(,"status":{"phase":"Succeeded"}})";
        }
        c->mock_pods.front() = {parse_pod_manifest(manifest), manifest};
        k.sync_assigned_pods();
        k.monitor_and_report_pod_statuses();
        assert(c->status_writes == writes + (replace ? 1 : 0));
        if (replace) {
            assert(c->last_pod_status_patch.find(R"("uid":"new-uid")") != std::string::npos);
            assert(c->last_pod_status_patch.find(R"("phase":"Running")") != std::string::npos);
        }
    }
}

void test_kubelet_restart_policy() {
    std::cout << "[RUN] test_kubelet_restart_policy" << std::endl;
    using kube32::runtime::ContainerPhase;
    auto exited = [](MockControlledRuntime& rt, int32_t code) {
        rt.mock_status.phase = ContainerPhase::Terminated;
        rt.mock_status.exit_code = code;
        rt.mock_status.termination_reason = code == 0 ? "Completed" : "Error";
        rt.mock_status.exit_message = "entry point returned " + std::to_string(code);
    };

    // Never: app_main returned 3 -> Failed with exit code 3, no restart
    {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        MockKubeClient* c = client.get();
        KubePod pod; pod.name = "job-never"; pod.namespace_name = "default"; pod.node_name = "test-node-01";
        c->mock_pods.emplace_back(pod, pod_manifest_with_policy("job-never", "Never"));
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        exited(rt, 3);
        k.monitor_and_report_pod_statuses();
        const std::string& p = c->last_pod_status_patch;
        assert(p.find("\"phase\":\"Failed\"") != std::string::npos);
        assert(p.find("\"exitCode\":3") != std::string::npos);
        assert(p.find("\"reason\":\"Error\"") != std::string::npos);
        assert(p.find("\"restartCount\":0") != std::string::npos);
        assert(rt.terminate_count == 1);   // container released
        k.sync_assigned_pods();
        assert(rt.deploy_count == 1);      // never restarted
    }

    // OnFailure: exit 0 completes the pod
    {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        MockKubeClient* c = client.get();
        KubePod pod; pod.name = "job-ok"; pod.namespace_name = "default"; pod.node_name = "test-node-01";
        c->mock_pods.emplace_back(pod, pod_manifest_with_policy("job-ok", "OnFailure"));
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        exited(rt, 0);
        k.monitor_and_report_pod_statuses();
        assert(c->last_pod_status_patch.find("\"phase\":\"Succeeded\"") != std::string::npos);
        assert(c->last_pod_status_patch.find("\"exitCode\":0") != std::string::npos);
    }

    // OnFailure: a trap is restarted after the back-off, which doubles
    {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        cfg.restart_backoff_initial_ms = 300;
        cfg.restart_backoff_max_ms = 1000;
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        MockKubeClient* c = client.get();
        KubePod pod; pod.name = "crasher"; pod.namespace_name = "default"; pod.node_name = "test-node-01";
        pod.uid = "first-crasher";
        c->mock_pods.emplace_back(pod, pod_manifest_with_policy("crasher", "OnFailure"));
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        rt.mock_status.phase = ContainerPhase::Failed;
        rt.mock_status.exit_code = 136;
        rt.mock_status.termination_reason = "Error";
        rt.mock_status.exit_message = "wasm trap: integer divide by zero";
        k.monitor_and_report_pod_statuses();
        std::string p = c->last_pod_status_patch;
        assert(p.find("\"phase\":\"Running\"") != std::string::npos);
        assert(p.find("\"waiting\":{\"reason\":\"CrashLoopBackOff\"") != std::string::npos);
        assert(p.find("\"lastState\":{\"terminated\":{\"exitCode\":136,\"reason\":\"Error\"") != std::string::npos);
        assert(p.find("\"restartCount\":0") != std::string::npos);
        LocalPodRecord rec;
        assert(k.get_pod_record("default/crasher", rec));
        assert(rec.execution_phase == PodExecutionPhase::CrashLoopBackOff);
        uint64_t now = kube32::osal::System::get_uptime_ms();
        assert(rec.next_restart_allowed_ms > now && rec.next_restart_allowed_ms - now <= 300);
        k.sync_assigned_pods();
        assert(rt.deploy_count == 1);       // still backing off
        // A line of the stopped container not yet shipped when the restart comes
        kube32::runtime::PodLogStore::runtime().append("default/crasher", "old container's last line");
        kube32::osal::Thread::sleep_ms(350);
        k.sync_assigned_pods();
        assert(rt.deploy_count == 2);       // restarted
        // Shipped lines name the container instance that wrote them
        kube32::runtime::PodLogStore::runtime().append("default/crasher", "new container");
        k.ship_pod_logs();
        assert(c->shipped_logs.find("\"uid\":\"first-crasher\"") != std::string::npos);
        assert(c->shipped_logs.find("\"r\":0,\"m\":\"old container's last line\"") != std::string::npos);
        assert(c->shipped_logs.find("\"r\":1,\"m\":\"new container\"") != std::string::npos);
        p = c->last_pod_status_patch;
        assert(p.find("\"phase\":\"Running\"") != std::string::npos);
        assert(p.find("\"restartCount\":1") != std::string::npos);
        assert(p.find("\"lastState\":{\"terminated\":{\"exitCode\":136") != std::string::npos);
        rt.mock_status.phase = ContainerPhase::Failed;
        rt.mock_status.exit_code = 137;
        rt.mock_status.termination_reason = "OOMKilled";
        k.monitor_and_report_pod_statuses();
        assert(k.get_pod_record("default/crasher", rec));
        now = kube32::osal::System::get_uptime_ms();
        assert(rec.next_restart_allowed_ms - now > 300 && rec.next_restart_allowed_ms - now <= 600);   // doubled
        assert(rec.restart_count == 1);
    }

    // Always: even exit 0 is restarted
    {
        KubeletConfig cfg;
        cfg.node_name = "test-node-01";
        MockControlledRuntime rt;
        auto client = std::make_unique<MockKubeClient>();
        MockKubeClient* c = client.get();
        KubePod pod; pod.name = "server"; pod.namespace_name = "default"; pod.node_name = "test-node-01";
        c->mock_pods.emplace_back(pod, pod_manifest_with_policy("server", "Always"));
        Kubelet k(cfg, rt, std::move(client));
        k.sync_assigned_pods();
        exited(rt, 0);
        k.monitor_and_report_pod_statuses();
        assert(c->last_pod_status_patch.find("CrashLoopBackOff") != std::string::npos);
        assert(c->last_pod_status_patch.find("back-off 10s restarting failed container=main pod=server_default(u-server)") != std::string::npos);
    }
    std::cout << "[PASS] test_kubelet_restart_policy" << std::endl;
}

void test_http_chunked_response_decoding() {
    std::cout << "[RUN] test_http_chunked_response_decoding" << std::endl;

    // 1. Header Detection: Various casings, commas, parameters
    assert(HttpKubeClient::is_chunked_transfer_encoding("Transfer-Encoding: chunked\r\n"));
    assert(HttpKubeClient::is_chunked_transfer_encoding("transfer-encoding: chunked\r\n"));
    assert(HttpKubeClient::is_chunked_transfer_encoding("TRANSFER-ENCODING: CHUNKED\r\n"));
    assert(HttpKubeClient::is_chunked_transfer_encoding("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n"));
    assert(HttpKubeClient::is_chunked_transfer_encoding("Transfer-Encoding: gzip, chunked\r\n"));
    assert(HttpKubeClient::is_chunked_transfer_encoding("Transfer-Encoding: chunked; charset=utf-8\r\n"));
    assert(!HttpKubeClient::is_chunked_transfer_encoding("Content-Length: 42\r\nContent-Type: application/json\r\n"));
    assert(!HttpKubeClient::is_chunked_transfer_encoding("Transfer-Encoding: gzip\r\n"));
    assert(!HttpKubeClient::is_chunked_transfer_encoding(""));

    // 2. Single Chunk (exact wire format emitted by TableSerializer)
    std::string single_chunk = "3D\r\n{\"kind\":\"PodList\",\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}\r\n0\r\n\r\n";
    std::string decoded = HttpKubeClient::decode_chunked_body(single_chunk);
    assert(decoded == "{\"kind\":\"PodList\",\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}");

    // Verify models::parse_json parses cleanly without error
    kube32::models::JsonValue doc;
    std::string err;
    assert(kube32::models::parse_json(decoded, doc, err));
    assert(doc.is_object());
    assert(doc.get("kind") && doc.get("kind")->string() == "PodList");

    // 3. Multi-Chunk Streaming
    std::string multi_chunk = "12\r\n{\"kind\":\"PodList\",\r\n2B\r\n\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}\r\n0\r\n\r\n";
    std::string multi_decoded = HttpKubeClient::decode_chunked_body(multi_chunk);
    assert(multi_decoded == "{\"kind\":\"PodList\",\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}");
    assert(kube32::models::parse_json(multi_decoded, doc, err));

    // 4. Chunk Extensions and Whitespace
    std::string ext_chunk = "  3D ;ext=param;foo=bar\r\n{\"kind\":\"PodList\",\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}\r\n0;terminal-ext\r\n\r\n";
    std::string ext_decoded = HttpKubeClient::decode_chunked_body(ext_chunk);
    assert(ext_decoded == "{\"kind\":\"PodList\",\"apiVersion\":\"v1\",\"metadata\":{},\"items\":[]}");

    // 5. Trailers Discarded After Terminal 0 Chunk
    std::string trailer_chunk = "13\r\n{\"status\":\"Active\"}\r\n0\r\nTrailer-Header: checksum\r\n\r\n";
    std::string trailer_decoded = HttpKubeClient::decode_chunked_body(trailer_chunk);
    assert(trailer_decoded == "{\"status\":\"Active\"}");

    // 6. Non-Chunked Payload Handling
    assert(!HttpKubeClient::is_chunked_transfer_encoding("Content-Length: 32\r\n"));

    std::cout << "[PASS] test_http_chunked_response_decoding" << std::endl;
}

// A worker restarts only when its kubelet has had no answer for 90 s and its
// heap has no 12 KiB block left
static void test_stalled_on_heap() {
    using kube32::kubelet::stalled_on_heap;
    assert(!stalled_on_heap(100000, 0, 20000, 4096));        // 80 s since the kubelet started
    assert(stalled_on_heap(120000, 0, 20000, 4096));         // 100 s, no answer, 4 KB block
    assert(!stalled_on_heap(120000, 0, 20000, 31744));       // the heap is whole: the control plane is away
    assert(!stalled_on_heap(200000, 150000, 20000, 4096));   // answered 50 s ago
    assert(stalled_on_heap(260000, 150000, 20000, 7680));    // answered 110 s ago, 7.5 KB block
    std::cout << "[PASS] test_stalled_on_heap" << std::endl;
}

int main() {
    test_stalled_on_heap();
    // Pods in these tests reference images that must exist in the local registry
    static const uint8_t k_min_wasm[] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    for (const char* key : {"sensor", "gpio", "trap", "trap2", "app", "test"}) {
        kube32::runtime::ImageRegistry::instance().add({key, k_min_wasm, sizeof(k_min_wasm)});
    }

    std::cout << "========================================" << std::endl;
    std::cout << " Running ESP32 Kubelet Node Agent Tests " << std::endl;
    std::cout << "========================================" << std::endl;

    test_node_status_reporter();
    test_kubelet_mock_registration_and_heartbeat();
    test_kubelet_differential_pod_sync();
    test_kubelet_recreated_pod_replaces_old();
    test_kubelet_restart_history_after_node_restart();
    test_kubelet_max_pods();
    test_kubelet_cpu_admission();
    test_metrics_full_node();
    test_kubelet_releases_stale_before_admission();
    test_kubelet_starts_per_sync();
    test_kubelet_thread_lifecycle();
    test_kubelet_capability_admission_rejection();
    test_kubelet_dynamic_trap_status_reporting();
    test_kubelet_init_logs();
    test_kubelet_rechecks_readiness();
    test_kubelet_restart_policy();
    test_kubelet_retries_terminal_status();
    test_http_chunked_response_decoding();

    std::cout << "All Kubelet tests passed successfully!" << std::endl;
    return 0;
}
