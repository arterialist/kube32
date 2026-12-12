#include "kubelet/kubelet.hpp"
#include "kubelet/node_status_reporter.hpp"
#include "kubelet/kube_api_client.hpp"
#include "runtime/wasm_runtime.hpp"
#include "runtime/image_registry.hpp"
#include "hal/capability_firewall.hpp"
#include "hal/sd_card.hpp"
#include "osal/system.hpp"
#include <unistd.h>

#include <iostream>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <new>
#include <vector>
#include <string>
#include <sstream>

// Allocations made by the test's own thread while counting is on
static thread_local bool g_count_allocs = false;
static std::atomic<size_t> g_allocs{0};
void* operator new(size_t n) {
    if (g_count_allocs) g_allocs.fetch_add(1);
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new[](size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

using namespace kube32::kubelet;
using namespace kube32::models;

// =============================================================================
// Mock Kube API Client
// =============================================================================
class RecordingKubeClient : public KubeApiClient {
public:
    bool registered{false};
    int register_count{0};
    std::string last_node_registration_json;
    bool node_patched{false};
    std::string last_node_patch;
    std::vector<std::string> all_node_patches;

    std::vector<std::pair<KubePod, std::string>> mock_pods;
    std::string last_pod_status_patch;
    std::vector<std::pair<std::string, std::string>> pod_status_history; // (pod, patch)

    bool node_exists{false};   // the Node outlived the kubelet: registration answers 409

    bool register_node(std::string_view node_json, bool& out_conflict) override {
        register_count++;
        registered = true;
        last_node_registration_json = node_json;
        out_conflict = node_exists;
        return true;
    }

    bool patch_node_status(const std::string& node_name, std::string_view patch_json) override {
        (void)node_name;
        node_patched = true;
        last_node_patch = patch_json;
        all_node_patches.emplace_back(patch_json);
        return true;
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
        last_pod_status_patch = status_patch_json;
        pod_status_history.emplace_back(ns + "/" + name, status_patch_json);
        return true;
    }

    void reset_patches() {
        node_patched = false;
        last_node_patch.clear();
        last_pod_status_patch.clear();
    }
};

// =============================================================================
// Mock Controlled Runtime for Verifying Deployment and Execution
// =============================================================================
class DeepControlledRuntime : public kube32::runtime::Runtime {
public:
    kube32::runtime::ContainerStatus mock_status;
    std::vector<std::string> deployed_workloads;
    std::vector<std::string> started_workloads;
    std::vector<std::string> terminated_workloads;
    int deploy_call_count{0};
    int start_call_count{0};

    bool deploy_workload(const std::string& pod_id, const uint8_t* wasm_bytes, size_t len, uint32_t memory_limit_bytes) override {
        (void)wasm_bytes; (void)len; (void)memory_limit_bytes;
        deploy_call_count++;
        deployed_workloads.push_back(pod_id);
        return true;
    }

    bool start(const std::string& pod_id) override {
        start_call_count++;
        started_workloads.push_back(pod_id);
        return true;
    }

    bool pause(const std::string& pod_id) override { (void)pod_id; return true; }

    bool terminate(const std::string& pod_id) override {
        terminated_workloads.push_back(pod_id);
        return true;
    }

    kube32::runtime::ContainerStatus get_status(const std::string& pod_id) override {
        (void)pod_id;
        return mock_status;
    }

    void reset() {
        deployed_workloads.clear();
        started_workloads.clear();
        terminated_workloads.clear();
        deploy_call_count = 0;
        start_call_count = 0;
    }
};

// =============================================================================
// Hardware Pin Admission Rejection Verification
// =============================================================================
void test_hardware_pin_admission_rejection() {
    std::cout << "\n==================================================================" << std::endl;
    std::cout << " Hardware Pin Admission Rejection                               " << std::endl;
    std::cout << "==================================================================" << std::endl;

    // The set of reserved pins that MUST be rejected:
    // Strapping / Boot: GPIO 0
    // Octal Flash/PSRAM: GPIO 26, 27, 28, 29, 30, 31, 32
    // UART0 Console: GPIO 43, 44
    // USB: GPIO 19, 20
    const std::vector<uint32_t> reserved_boot_pins = {0};
    const std::vector<uint32_t> reserved_flash_psram_pins = {26, 27, 28, 29, 30, 31, 32};
    const std::vector<uint32_t> reserved_uart0_pins = {43, 44};
    const std::vector<uint32_t> reserved_usb_pins = {19, 20};

    std::vector<uint32_t> all_forbidden_pins;
    all_forbidden_pins.insert(all_forbidden_pins.end(), reserved_boot_pins.begin(), reserved_boot_pins.end());
    all_forbidden_pins.insert(all_forbidden_pins.end(), reserved_flash_psram_pins.begin(), reserved_flash_psram_pins.end());
    all_forbidden_pins.insert(all_forbidden_pins.end(), reserved_uart0_pins.begin(), reserved_uart0_pins.end());
    all_forbidden_pins.insert(all_forbidden_pins.end(), reserved_usb_pins.begin(), reserved_usb_pins.end());

    KubeletConfig cfg;
    cfg.node_name = "esp32-node-c1";
    cfg.node_ip = "192.168.4.10";

    for (uint32_t pin : all_forbidden_pins) {
        kube32::hal::CapabilityFirewall::instance().reset();

        DeepControlledRuntime mock_rt;
        auto mock_client = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref = mock_client.get();

        Kubelet kubelet(cfg, mock_rt, std::move(mock_client));

        std::string pod_name = "test-bad-pin-" + std::to_string(pin);
        std::string pod_key = "default/" + pod_name;

        KubePod pod;
        pod.name = pod_name;
        pod.namespace_name = "default";
        pod.node_name = cfg.node_name;
        pod.status = "Pending";

        // Test with esp32.io/gpio-<pin> prefix
        std::string manifest = "{\n"
            "  \"metadata\": { \"name\": \"" + pod_name + "\", \"namespace\": \"default\" },\n"
            "  \"spec\": {\n"
            "    \"nodeName\": \"" + cfg.node_name + "\",\n"
            "    \"containers\": [{\n"
            "      \"name\": \"worker\",\n"
            "      \"image\": \"wasm://sensor\",\n"
            "      \"resources\": { \"requests\": { \"esp32.io/gpio-" + std::to_string(pin) + "\": \"1\" } }\n"
            "    }]\n"
            "  }\n"
            "}";

        client_ref->mock_pods.emplace_back(pod, manifest);

        // Execute sync
        kubelet.sync_assigned_pods();

        // 1. Assert local pod record state
        LocalPodRecord rec;
        bool found = kubelet.get_pod_record(pod_key, rec);
        assert(found);
        assert(rec.execution_phase == PodExecutionPhase::Failed);
        assert(rec.last_error_message.find("Capability Admission Rejected") != std::string::npos);
        assert(rec.last_error_message.find("reserved or unsafe") != std::string::npos);

        // 2. Assert status patch sent to API client
        assert(!client_ref->last_pod_status_patch.empty());
        assert(client_ref->last_pod_status_patch.find("\"phase\":\"Failed\"") != std::string::npos);
        assert(client_ref->last_pod_status_patch.find("\"reason\":\"CapabilityAdmissionFailed\"") != std::string::npos);
        assert(client_ref->last_pod_status_patch.find("\"exitCode\":1") != std::string::npos);

        // 3. Assert Wasm bytecode was NEVER deployed or started
        assert(mock_rt.deploy_call_count == 0);
        assert(mock_rt.start_call_count == 0);
        assert(mock_rt.deployed_workloads.empty());
        assert(mock_rt.started_workloads.empty());

        // Now test the exact same pin with "esp.io/gpio-<pin>" alias
        kube32::hal::CapabilityFirewall::instance().reset();
        DeepControlledRuntime mock_rt2;
        auto mock_client2 = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref2 = mock_client2.get();

        Kubelet kubelet2(cfg, mock_rt2, std::move(mock_client2));
        std::string pod_name_alias = "test-bad-pin-alias-" + std::to_string(pin);
        std::string pod_key_alias = "default/" + pod_name_alias;

        KubePod pod2;
        pod2.name = pod_name_alias;
        pod2.namespace_name = "default";
        pod2.node_name = cfg.node_name;
        pod2.status = "Pending";

        std::string manifest_alias = "{\n"
            "  \"metadata\": { \"name\": \"" + pod_name_alias + "\", \"namespace\": \"default\" },\n"
            "  \"spec\": {\n"
            "    \"nodeName\": \"" + cfg.node_name + "\",\n"
            "    \"containers\": [{\n"
            "      \"name\": \"worker\",\n"
            "      \"image\": \"wasm://sensor\",\n"
            "      \"resources\": { \"requests\": { \"esp.io/gpio-" + std::to_string(pin) + "\": \"1\" } }\n"
            "    }]\n"
            "  }\n"
            "}";

        client_ref2->mock_pods.emplace_back(pod2, manifest_alias);
        kubelet2.sync_assigned_pods();

        LocalPodRecord rec2;
        assert(kubelet2.get_pod_record(pod_key_alias, rec2));
        assert(rec2.execution_phase == PodExecutionPhase::Failed);
        assert(client_ref2->last_pod_status_patch.find("\"reason\":\"CapabilityAdmissionFailed\"") != std::string::npos);
        assert(mock_rt2.deploy_call_count == 0);
        assert(mock_rt2.start_call_count == 0);

        std::cout << "  [PASS] Pin GPIO " << pin << " strictly rejected (both esp32.io and esp.io). Bytecode never deployed." << std::endl;
    }

    // 4. Test direct UART0 peripheral request ("esp32.io/uart-0")
    {
        kube32::hal::CapabilityFirewall::instance().reset();
        DeepControlledRuntime mock_rt;
        auto mock_client = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref = mock_client.get();

        Kubelet kubelet(cfg, mock_rt, std::move(mock_client));
        std::string pod_name = "test-bad-uart0";
        KubePod pod;
        pod.name = pod_name;
        pod.namespace_name = "default";
        pod.node_name = cfg.node_name;
        pod.status = "Pending";

        std::string manifest = "{\n"
            "  \"metadata\": { \"name\": \"" + pod_name + "\", \"namespace\": \"default\" },\n"
            "  \"spec\": {\n"
            "    \"nodeName\": \"" + cfg.node_name + "\",\n"
            "    \"containers\": [{\n"
            "      \"name\": \"worker\",\n"
            "      \"image\": \"wasm://uart\",\n"
            "      \"resources\": { \"requests\": { \"esp32.io/uart-0\": \"1\" } }\n"
            "    }]\n"
            "  }\n"
            "}";

        client_ref->mock_pods.emplace_back(pod, manifest);
        kubelet.sync_assigned_pods();

        LocalPodRecord rec;
        assert(kubelet.get_pod_record("default/" + pod_name, rec));
        assert(rec.execution_phase == PodExecutionPhase::Failed);
        assert(client_ref->last_pod_status_patch.find("\"reason\":\"CapabilityAdmissionFailed\"") != std::string::npos);
        assert(mock_rt.deploy_call_count == 0);
        assert(mock_rt.start_call_count == 0);
        std::cout << "  [PASS] Direct UART0 (esp32.io/uart-0) strictly rejected. Bytecode never deployed." << std::endl;
    }

    // 5. Test out-of-range GPIO pin (e.g. GPIO 65)
    {
        kube32::hal::CapabilityFirewall::instance().reset();
        DeepControlledRuntime mock_rt;
        auto mock_client = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref = mock_client.get();

        Kubelet kubelet(cfg, mock_rt, std::move(mock_client));
        std::string pod_name = "test-bad-pin-out-of-range";
        KubePod pod;
        pod.name = pod_name;
        pod.namespace_name = "default";
        pod.node_name = cfg.node_name;
        pod.status = "Pending";

        std::string manifest = "{\n"
            "  \"metadata\": { \"name\": \"" + pod_name + "\", \"namespace\": \"default\" },\n"
            "  \"spec\": {\n"
            "    \"nodeName\": \"" + cfg.node_name + "\",\n"
            "    \"containers\": [{\n"
            "      \"name\": \"worker\",\n"
            "      \"image\": \"wasm://sensor\",\n"
            "      \"resources\": { \"requests\": { \"esp32.io/gpio-65\": \"1\" } }\n"
            "    }]\n"
            "  }\n"
            "}";

        client_ref->mock_pods.emplace_back(pod, manifest);
        kubelet.sync_assigned_pods();

        LocalPodRecord rec;
        assert(kubelet.get_pod_record("default/" + pod_name, rec));
        assert(rec.execution_phase == PodExecutionPhase::Failed);
        assert(client_ref->last_pod_status_patch.find("\"reason\":\"CapabilityAdmissionFailed\"") != std::string::npos);
        assert(mock_rt.deploy_call_count == 0);
        std::cout << "  [PASS] Out-of-range GPIO (GPIO 65) strictly rejected. Bytecode never deployed." << std::endl;
    }

    std::cout << "[PASS] (11 hardware pin scenarios passed)." << std::endl;
}

// =============================================================================
// Dynamic Trap Exit Codes Verification
// =============================================================================
void test_dynamic_trap_exit_codes() {
    std::cout << "\n==================================================================" << std::endl;
    std::cout << " Dynamic Trap Exit Codes                                        " << std::endl;
    std::cout << "==================================================================" << std::endl;

    KubeletConfig cfg;
    cfg.node_name = "esp32-node-c2";
    cfg.node_ip = "192.168.4.11";

    struct TrapTestCase {
        std::string name;
        int32_t exit_code;
        std::string reason;
        std::string exit_message;
    };

    std::vector<TrapTestCase> cases = {
        {"div-zero-pod", 136, "Error", "wasm trap: integer divide by zero"},
        {"unreachable-pod", 134, "Error", "wasm trap: unreachable"},
        {"segv-pod", 139, "Error", "wasm trap: out of bounds memory access"},
        {"oom-pod", 137, "OOMKilled", "memory.grow refused at the pod memory limit of 64 KiB, then wasm trap: unreachable"},
        {"stopped-pod", 137, "Error", "stopped by the kubelet (wasm trap: out of gas)"},
        {"budget-pod", 152, "Error", "wasm trap: out of gas: a call used its whole execution budget of 4000000000 gas units (kube32.io/execution-budget)"},
        {"stack-pod", 139, "Error", "wasm trap: stack overflow"}
    };

    for (const auto& tc : cases) {
        kube32::hal::CapabilityFirewall::instance().reset();

        DeepControlledRuntime mock_rt;
        auto mock_client = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref = mock_client.get();

        KubePod pod;
        pod.name = tc.name;
        pod.namespace_name = "default";
        pod.node_name = cfg.node_name;
        pod.status = "Pending";

        std::string manifest = "{\n"
            "  \"metadata\": { \"name\": \"" + tc.name + "\", \"namespace\": \"default\" },\n"
            "  \"spec\": {\n"
            "    \"nodeName\": \"" + cfg.node_name + "\",\n"
            "    \"restartPolicy\": \"Never\",\n"
            "    \"containers\": [{ \"name\": \"worker\", \"image\": \"wasm://" + tc.name + "\" }]\n"
            "  }\n"
            "}";

        client_ref->mock_pods.emplace_back(pod, manifest);

        Kubelet kubelet(cfg, mock_rt, std::move(mock_client));
        // 1. Initial sync starts the pod
        kubelet.sync_assigned_pods();
        assert(mock_rt.deploy_call_count == 1);
        assert(mock_rt.start_call_count == 1);
        assert(client_ref->last_pod_status_patch.find("\"phase\":\"Running\"") != std::string::npos);

        // 2. Inject dynamic trap in runtime
        mock_rt.mock_status.phase = kube32::runtime::ContainerPhase::Failed;
        mock_rt.mock_status.exit_code = tc.exit_code;
        mock_rt.mock_status.termination_reason = tc.reason;
        mock_rt.mock_status.exit_message = tc.exit_message;

        // 3. Trigger Kubelet status monitoring loop
        client_ref->reset_patches();
        kubelet.monitor_and_report_pod_statuses();

        // 4. Assert exact exit code and reason serialization
        const std::string& patch = client_ref->last_pod_status_patch;
        assert(!patch.empty());
        assert(patch.find("\"phase\":\"Failed\"") != std::string::npos);

        std::string expected_exit_code = "\"exitCode\":" + std::to_string(tc.exit_code);
        std::string expected_reason = "\"reason\":\"" + tc.reason + "\"";

        assert(patch.find(expected_exit_code) != std::string::npos);
        assert(patch.find(expected_reason) != std::string::npos);

        // Assert local record matches
        LocalPodRecord rec;
        assert(kubelet.get_pod_record("default/" + tc.name, rec));
        assert(rec.execution_phase == PodExecutionPhase::Failed);
        assert(rec.restart_count == 0);  // restartPolicy Never

        std::cout << "  [PASS] Trap: " << tc.name << " -> ExitCode=" << tc.exit_code
                  << " (" << tc.reason << ") correctly serialized into status patch." << std::endl;
    }

    std::cout << "[PASS] (All dynamic trap codes & reasons match specification)." << std::endl;
}

// =============================================================================
// Dynamic Node Telemetry Verification
// =============================================================================
void test_dynamic_node_telemetry() {
    std::cout << "\n==================================================================" << std::endl;
    std::cout << " Dynamic Node Telemetry                                          " << std::endl;
    std::cout << "==================================================================" << std::endl;

    kube32::hal::CapabilityFirewall::instance().reset();

    NodeStatusReporter reporter("esp32-node-telemetry", "192.168.4.100");

    // Phase 1: Baseline telemetry
    NodeTelemetry t_base = reporter.collect_telemetry();
    std::cout << "  [INFO] Initial Allocatable GPIO: " << t_base.allocatable_gpio_count
              << ", Total GPIO: " << t_base.total_gpio_count << std::endl;
    const auto base = static_cast<uint32_t>(t_base.allocatable_gpio_count);
    const auto claimed3 = base - 3;
    assert(base > 3);
    assert(t_base.total_gpio_count >= t_base.allocatable_gpio_count);
    const std::string base_s = std::to_string(base);
    const std::string claimed3_s = std::to_string(claimed3);

    std::string patch_base = reporter.build_heartbeat_patch_json(t_base, false);
    assert(patch_base.find("\"esp32.io/gpio\":\"" + base_s + "\"") != std::string::npos);
    assert(patch_base.find("\"esp.io/gpio\":\"" + base_s + "\"") != std::string::npos);

    // Phase 2: Claim 3 generic GPIO pins via pod manifest
    std::string pod_manifest_3gpio = R"({
        "spec": {
            "containers": [{
                "name": "sensor-reader",
                "resources": { "requests": { "esp32.io/gpio": "3" } }
            }]
        }
    })";

    std::string fw_err;
    bool reg_ok = kube32::hal::CapabilityFirewall::instance().register_pod("default/sensor-reader", pod_manifest_3gpio, fw_err);
    assert(reg_ok);
    assert(fw_err.empty());

    NodeTelemetry t_claimed = reporter.collect_telemetry();
    std::cout << "  [INFO] After claiming 3 GPIOs -> Allocatable GPIO: " << t_claimed.allocatable_gpio_count << std::endl;
    assert(t_claimed.allocatable_gpio_count == claimed3);

    std::string patch_claimed = reporter.build_heartbeat_patch_json(t_claimed, false);
    assert(patch_claimed.find("\"esp32.io/gpio\":\"" + claimed3_s + "\"") != std::string::npos);
    assert(patch_claimed.find("\"esp.io/gpio\":\"" + claimed3_s + "\"") != std::string::npos);

    // Phase 3: Unregister pod and verify the allocatable count is restored
    kube32::hal::CapabilityFirewall::instance().unregister_pod("default/sensor-reader");

    NodeTelemetry t_restored = reporter.collect_telemetry();
    std::cout << "  [INFO] After unregistering pod -> Allocatable GPIO: " << t_restored.allocatable_gpio_count << std::endl;
    assert(t_restored.allocatable_gpio_count == base);

    std::string patch_restored = reporter.build_heartbeat_patch_json(t_restored, false);
    assert(patch_restored.find("\"esp32.io/gpio\":\"" + base_s + "\"") != std::string::npos);
    assert(patch_restored.find("\"esp.io/gpio\":\"" + base_s + "\"") != std::string::npos);

    // Phase 4: Full Kubelet instance heartbeat reporting cycle with client inspection
    {
        KubeletConfig cfg;
        cfg.node_name = "esp32-node-telemetry";
        cfg.node_ip = "192.168.4.100";

        DeepControlledRuntime mock_rt;
        auto mock_client = std::make_unique<RecordingKubeClient>();
        RecordingKubeClient* client_ref = mock_client.get();

        Kubelet kubelet(cfg, mock_rt, std::move(mock_client));

        // Reconcile registration
        kubelet.reconcile_node_registration();
        assert(client_ref->registered);
        assert(client_ref->last_node_registration_json.find("\"esp32.io/gpio\":\"" + base_s + "\"") != std::string::npos);

        // Heartbeat with 0 claimed
        kubelet.report_heartbeat();
        assert(client_ref->last_node_patch.find("\"esp32.io/gpio\":\"" + base_s + "\"") != std::string::npos);

        // Claim 3 pins via firewall
        reg_ok = kube32::hal::CapabilityFirewall::instance().register_pod("default/sensor-reader", pod_manifest_3gpio, fw_err);
        assert(reg_ok);

        // Heartbeat with 3 claimed
        client_ref->reset_patches();
        kubelet.report_heartbeat();
        assert(client_ref->last_node_patch.find("\"esp32.io/gpio\":\"" + claimed3_s + "\"") != std::string::npos);

        // Unregister pod
        kube32::hal::CapabilityFirewall::instance().unregister_pod("default/sensor-reader");

        // Heartbeat after unregister
        client_ref->reset_patches();
        kubelet.report_heartbeat();
        assert(client_ref->last_node_patch.find("\"esp32.io/gpio\":\"" + base_s + "\"") != std::string::npos);
        std::cout << "  [PASS] Kubelet heartbeat cycle tracks allocatable GPIO as pins are claimed and released." << std::endl;
    }

    // Phase 5: Claim every allocatable pin
    {
        std::string pod_manifest_14gpio = "{\"spec\": {\"containers\": [{\"name\": \"greedy-gpio\", "
            "\"resources\": { \"requests\": { \"esp32.io/gpio\": \"" + base_s + "\" } }}]}}";

        reg_ok = kube32::hal::CapabilityFirewall::instance().register_pod("default/greedy-gpio", pod_manifest_14gpio, fw_err);
        assert(reg_ok);

        NodeTelemetry t_max = reporter.collect_telemetry();
        assert(t_max.allocatable_gpio_count == 0);
        std::string patch_zero = reporter.build_heartbeat_patch_json(t_max, false);
        assert(patch_zero.find("\"esp32.io/gpio\":\"0\"") != std::string::npos);

        // Claim remaining physical safe pins until firewall exhaustion
        // Count the safe pins in KUBE32_SAFE_GPIO_MASK
        uint32_t remaining_safe = 0;
        for (uint32_t p = 1; p < 64; ++p) {
            if ((kube32::hal::KUBE32_SAFE_GPIO_MASK & (1ULL << p)) != 0) remaining_safe++;
        }
        std::cout << "  [INFO] Total physical safe GPIO pins in firewall: " << remaining_safe << std::endl;

        // Claim all remaining safe pins
        uint32_t to_claim = remaining_safe - base;
        std::string pod_manifest_rest = "{\n"
            "  \"spec\": {\n"
            "    \"containers\": [{\n"
            "      \"name\": \"rest-gpio\",\n"
            "      \"resources\": { \"requests\": { \"esp32.io/gpio\": \"" + std::to_string(to_claim) + "\" } }\n"
            "    }]\n"
            "  }\n"
            "}";
        reg_ok = kube32::hal::CapabilityFirewall::instance().register_pod("default/rest-gpio", pod_manifest_rest, fw_err);
        assert(reg_ok);

        // Now firewall is 100% physically exhausted: next pin request MUST fail
        std::string pod_manifest_1more = R"({
            "spec": {
                "containers": [{
                    "name": "one-more",
                    "resources": { "requests": { "esp32.io/gpio": "1" } }
                }]
            }
        })";
        bool fail_ok = kube32::hal::CapabilityFirewall::instance().register_pod("default/one-more", pod_manifest_1more, fw_err);
        assert(!fail_ok);
        assert(fw_err.find("Insufficient allocatable GPIO") != std::string::npos);

        // Teardown all
        kube32::hal::CapabilityFirewall::instance().unregister_pod("default/greedy-gpio");
        kube32::hal::CapabilityFirewall::instance().unregister_pod("default/rest-gpio");
        NodeTelemetry t_restored_all = reporter.collect_telemetry();
        assert(t_restored_all.allocatable_gpio_count == base);
        std::cout << "  [PASS] Boundary condition (0 allocatable clamp, full physical exhaustion rejected, restoration) passed." << std::endl;
    }

    std::cout << "[PASS] (Dynamic telemetry transitions and boundaries verified)." << std::endl;
}

// The heartbeat patch is written into storage on the kubelet's stack: a
// heartbeat takes nothing from the heap, and the patch reads as
// build_heartbeat_patch_json's. One that does not fit is reported.
void test_heartbeat_patch_in_fixed_buffer() {
    std::cout << "\n[TEST] Heartbeat patch in a fixed buffer..." << std::endl;
    // A node with every device grant, PSRAM, all condition times: the
    // largest steady-state heartbeat
    NodeStatusReporter reporter("test-node-01", "192.168.4.2");
    reporter.set_max_pods(8);
    NodeTelemetry t = reporter.collect_telemetry();
    t.total_psram_bytes = 2u << 20;
    t.psram_allocatable_bytes = 1536u << 10;
    t.free_psram_bytes = 417532;
    t.memory_free_bytes = 1048000;
    t.free_heap_bytes = 61236;
    t.sd_present = t.has_display = t.has_keyboard = t.has_speaker = true;
    t.ready = true;
    t.ready_reason = "KubeletReady";
    snprintf(t.ready_message, sizeof(t.ready_message), "kubelet is posting ready status");
    t.heartbeat_unix_ms = t.ready_transition_unix_ms = t.memory_pressure_transition_unix_ms = 1793620800000ULL;
    t.firmware_reported = true;
    t.firmware_transition_unix_ms = 1793620800000ULL;
    snprintf(t.firmware_reason, sizeof(t.firmware_reason), "UpdateFailed");
    std::memset(t.firmware_message, 'm', sizeof(t.firmware_message) - 1);
    reporter.set_node_resources(NodeStatusReporter::resource_bits(t));

    char storage[NodeStatusReporter::kHeartbeatBufBytes];
    kube32::mem::FixedText patch(storage);
    g_allocs = 0;
    g_count_allocs = true;
    const bool fits = reporter.write_heartbeat_patch_json(patch, t, true) && reporter.write_heartbeat_patch_json(patch, t, false);
    g_count_allocs = false;
    assert(fits && g_allocs.load() == 0);
    const std::string buf(patch.view());
    assert(buf == reporter.build_heartbeat_patch_json(t, false));
    assert(buf.find("{\"type\":\"Ready\",\"status\":\"True\",\"reason\":\"KubeletReady\",\"message\":\"kubelet is posting ready status\","
                    "\"lastHeartbeatTime\":\"2026-11-02T12:00:00Z\",\"lastTransitionTime\":\"2026-11-02T12:00:00Z\"}") != std::string::npos);
    assert(buf.find("\"reason\":\"KubeletHasSufficientMemory\"") != std::string::npos);
    assert(buf.find("\"esp32.io/psram\":\"1536Ki\"") != std::string::npos);
    assert(buf.find("\"pods\":\"8\"") != std::string::npos);
    assert(buf.find("\"hardware.kube32.io/sd\":\"8\"") != std::string::npos);
    assert(buf.find("\"hardware.kube32.io/tft-display\":\"8\"") != std::string::npos);
    assert(buf.find("\"capacity\"") == std::string::npos);   // unchanged: allocatable only
    // What is free now rides along as annotations, exact bytes
    kube32::models::JsonValue doc;
    std::string why;
    assert(kube32::models::parse_json(buf, doc, why));
    const auto* annotations = doc.get("metadata")->get("annotations");
    assert(annotations->get_string("kube32.io/memory-free") == "1048000");
    assert(annotations->get_string("kube32.io/heap-free") == "61236");
    assert(annotations->get_string("kube32.io/psram-free") == "417532");
    assert(annotations->get_string("kube32.io/system-reserved") == "16Ki");
    kube32::models::PeripheralInventory hw;
    assert(hw.decode(annotations->get_string(kube32::models::kFreePeripherals)));
    assert(hw.gpio == t.peripherals.gpio && hw.pins == t.peripherals.pins);
    char small[64];
    kube32::mem::FixedText cut(small);
    assert(!reporter.write_heartbeat_patch_json(cut, t, false) && cut.overflowed() && cut.size() <= sizeof(small));
    std::cout << "[PASS] (" << buf.size() << " bytes, no allocation)" << std::endl;
}

// The time of condition `type` in a Node status JSON ("" without one)
static std::string condition_time(const std::string& json, const std::string& type, const char* field) {
    kube32::models::JsonValue doc;
    std::string err;
    assert(kube32::models::parse_json(json, doc, err));
    const kube32::models::JsonValue* conds = kube32::models::node_conditions(doc);
    assert(conds);
    for (const auto& c : conds->arr_val) {
        if (c.get_string("type", "") == type) return c.get_string(field, "");
    }
    return "";
}

// Every heartbeat carries lastHeartbeatTime; a condition's
// lastTransitionTime stays until its status changes
void test_condition_times() {
    std::cout << "\n[TEST] Node condition times..." << std::endl;
    DeepControlledRuntime rt;
    auto owned = std::make_unique<RecordingKubeClient>();
    RecordingKubeClient* client = owned.get();
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    Kubelet kubelet(cfg, rt, std::move(owned));
    kubelet.reconcile_node_registration();   // Ready False: no pod sync yet
    const std::string reg = client->last_node_registration_json;
    const std::string not_ready_since = condition_time(reg, "Ready", "lastTransitionTime");
    assert(!not_ready_since.empty() && !condition_time(reg, "Ready", "lastHeartbeatTime").empty());
    kubelet.report_heartbeat();
    std::string hb = client->last_node_patch;
    assert(condition_time(hb, "Ready", "lastTransitionTime") == not_ready_since);
    const std::string pressure_since = condition_time(hb, "MemoryPressure", "lastTransitionTime");
    assert(!pressure_since.empty());

    kube32::osal::Thread::sleep_ms(1100);   // times have whole seconds
    kubelet.sync_assigned_pods();            // Ready True from here
    kubelet.report_heartbeat();
    hb = client->last_node_patch;
    assert(hb.find("\"status\":\"True\",\"reason\":\"KubeletReady\"") != std::string::npos);
    const std::string ready_since = condition_time(hb, "Ready", "lastTransitionTime");
    assert(ready_since > not_ready_since);
    assert(condition_time(hb, "MemoryPressure", "lastTransitionTime") == pressure_since);
    const std::string beat = condition_time(hb, "Ready", "lastHeartbeatTime");
    kube32::osal::Thread::sleep_ms(1100);
    kubelet.report_heartbeat();
    hb = client->last_node_patch;
    assert(condition_time(hb, "Ready", "lastTransitionTime") == ready_since);
    assert(condition_time(hb, "Ready", "lastHeartbeatTime") > beat);
    std::cout << "[PASS] Ready since " << ready_since << ", MemoryPressure since " << pressure_since << std::endl;
}

// The JSON object `list` ("capacity" or "allocatable") in a Node or patch
static std::string resource_list(const std::string& json, const char* list) {
    kube32::models::JsonValue doc;
    std::string err;
    assert(kube32::models::parse_json(json, doc, err));
    const kube32::models::JsonValue* st = doc.get("status");
    const kube32::models::JsonValue* l = st ? st->get(list) : nullptr;
    return l ? l->to_string() : std::string();
}

// pods, the device grants as counts, the card's size and free space as
// annotations; a resource the node no longer has leaves the Node: null in a
// heartbeat after the card went, and in the registration patch over a Node
// from an earlier boot
void test_node_resources_come_and_go() {
    std::cout << "\n[TEST] Node resources come and go..." << std::endl;
    kube32::hal::CapabilityFirewall::instance().reset();
    char dir[] = "/tmp/k32_node_sd_XXXXXX";
    assert(mkdtemp(dir));
    setenv("KUBE32_SD_ROOT", dir, 1);
    kube32::hal::sd_unmount();
    assert(kube32::hal::sd_mount());

    DeepControlledRuntime rt;
    auto owned = std::make_unique<RecordingKubeClient>();
    RecordingKubeClient* client = owned.get();
    KubeletConfig cfg;
    cfg.node_name = "test-node-01";
    cfg.node_label_source = [] { return std::map<std::string, std::string>(); };
    Kubelet kubelet(cfg, rt, std::move(owned));
    kubelet.reconcile_node_registration();
    const std::string reg = client->last_node_registration_json;
    for (const char* list : {"capacity", "allocatable"}) {
        const std::string l = resource_list(reg, list);
        assert(l.find("\"pods\":\"64\"") != std::string::npos);
        assert(l.find("\"hardware.kube32.io/ipc\":\"64\"") != std::string::npos);
        assert(l.find("\"hardware.kube32.io/chip-temp\":\"64\"") != std::string::npos);
        assert(l.find("\"hardware.kube32.io/sd\":\"64\"") != std::string::npos);
        assert(l.find("tft-display") == std::string::npos && l.find("null") == std::string::npos);   // a generic board
    }
    bool annotated = false;
    for (const auto& p : client->all_node_patches) {
        annotated = annotated || (p.find("\"kube32.io/sd-capacity\":\"") != std::string::npos &&
                                  p.find("\"kube32.io/sd-free\":\"") != std::string::npos &&
                                  p.find("\"kube32.io/storage-medium\":\"sd\"") != std::string::npos &&
                                  p.find("\"kube32.io/storage-free\":\"") != std::string::npos &&
                                  p.find("\"kube32.io/storage-capacity\":\"") != std::string::npos);
    }
    assert(annotated);

    // The card goes: the next heartbeat takes the grant off, capacity included
    kube32::hal::sd_unmount();
    kubelet.report_heartbeat();
    std::string hb = client->last_node_patch;
    assert(resource_list(hb, "allocatable").find("\"hardware.kube32.io/sd\":null") != std::string::npos);
    assert(resource_list(hb, "capacity").find("\"hardware.kube32.io/sd\":null") != std::string::npos);
    kubelet.report_heartbeat();
    hb = client->last_node_patch;
    assert(hb.find("\"capacity\"") == std::string::npos && hb.find("hardware.kube32.io/sd") == std::string::npos);
    client->all_node_patches.clear();
    kubelet.refresh_node_labels();   // patches the annotations as well
    assert(!client->all_node_patches.empty());
    assert(client->all_node_patches.back().find("\"kube32.io/sd-capacity\":null") != std::string::npos);
    assert(client->all_node_patches.back().find("\"kube32.io/storage-medium\":null") != std::string::npos);

    // A new boot over the Node: everything this boot lacks is taken off
    auto owned2 = std::make_unique<RecordingKubeClient>();
    RecordingKubeClient* client2 = owned2.get();
    client2->node_exists = true;
    Kubelet rebooted(cfg, rt, std::move(owned2));
    rebooted.reconcile_node_registration();
    std::string over;   // the registration as a patch
    for (const auto& p : client2->all_node_patches) {
        if (over.empty() && p.find("\"nodeInfo\"") != std::string::npos) over = p;
    }
    assert(!over.empty());
    for (const char* list : {"capacity", "allocatable"}) {
        const std::string l = resource_list(over, list);
        assert(l.find("\"hardware.kube32.io/sd\":null") != std::string::npos);
        assert(l.find("\"hardware.kube32.io/tft-display\":null") != std::string::npos);
        assert(l.find("\"hardware.kube32.io/ipc\":\"64\"") != std::string::npos);
    }
    bool dropped = false;
    for (const auto& p : client2->all_node_patches) dropped = dropped || p.find("\"kube32.io/sd-free\":null") != std::string::npos;
    assert(dropped);
    unsetenv("KUBE32_SD_ROOT");
    rmdir(dir);
    std::cout << "[PASS]" << std::endl;
}

// Registering again over a Node that survived (after a reboot, or after
// rejected heartbeats on a node short of memory) patches it with the
// registration: a cordon set with kubectl cordon stays
void test_registration_keeps_cordon() {
    std::cout << "\n[TEST] Registration over a cordoned Node..." << std::endl;
    NodeStatusReporter reporter("test-node-01", "192.168.4.2");
    const std::string reg = reporter.build_registration_json(reporter.collect_telemetry());
    assert(reg.find("unschedulable") == std::string::npos);
    kube32::models::JsonValue node, patch;
    std::string err;
    assert(kube32::models::parse_json(R"({"metadata":{"name":"test-node-01"},"spec":{"unschedulable":true}})", node, err));
    assert(kube32::models::parse_json(reg, patch, err));
    kube32::models::apply_patch(node, patch, "application/merge-patch+json");
    assert(node.get("spec")->get_bool("unschedulable", false));
    std::cout << "[PASS]" << std::endl;
}

// =============================================================================
// MAIN ENTRY POINT
// =============================================================================
int main() {
    // Pods in these tests reference images that must exist in the local registry
    static const uint8_t k_min_wasm[] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    for (const char* key : {"sensor", "uart", "div-zero-pod", "unreachable-pod", "segv-pod", "oom-pod", "stopped-pod", "budget-pod", "stack-pod"}) {
        kube32::runtime::ImageRegistry::instance().add({key, k_min_wasm, sizeof(k_min_wasm)});
    }

    std::cout << "==================================================================" << std::endl;
    std::cout << " Kubelet Node Status Tests                                       " << std::endl;
    std::cout << " Testing: Hardware Admission, Dynamic Traps, Node Telemetry       " << std::endl;
    std::cout << "==================================================================" << std::endl;

    test_hardware_pin_admission_rejection();
    test_dynamic_trap_exit_codes();
    test_dynamic_node_telemetry();
    test_heartbeat_patch_in_fixed_buffer();
    test_registration_keeps_cordon();
    test_condition_times();
    test_node_resources_come_and_go();

    std::cout << "\n==================================================================" << std::endl;
    std::cout << " ALL KUBELET NODE STATUS TESTS PASSED                          " << std::endl;
    std::cout << "==================================================================" << std::endl;
    return 0;
}
