// Pod workers (AppPodHost::start_workers): pods on two workers tick at the
// same time, kube32.io/core places a pod, the balance moves a busy pod off a
// busy worker, pods that call each other in-process share a worker, and
// events reach each pod in order. The pods also call native imports
// (k32_matvec_i8, k32_log, k32_http_call) from both workers at once.

#include "pod_test_util.hpp"
#include "ipc/channel.hpp"
#include "runtime/pod_memory_pool.h"
#include "osal/system.hpp"
#include "osal/thread.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cassert>
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace kube32;
using runtime::AppPodHost;

static std::vector<uint8_t> corespin() {
    std::vector<uint8_t> b = k32test::read_file(std::string(KUBE32_SOURCE_DIR) + "/tests/data/corespin.wasm");
    assert(!b.empty() && "tests/data/corespin.wasm");
    return b;
}

static long json_num(const std::string& body, const std::string& key) {
    const size_t p = body.find("\"" + key + "\":");
    return p == std::string::npos ? -1 : std::strtol(body.c_str() + p + key.size() + 3, nullptr, 10);
}

static std::string stats(const std::string& pod) { return k32test::call_pod(pod, "/stats").body; }

static bool wait_for(const std::function<bool()>& ok, uint32_t ms) {
    const uint64_t until = osal::System::get_uptime_ms() + ms;
    while (osal::System::get_uptime_ms() < until) {
        if (ok()) return true;
        osal::Thread::sleep_ms(50);
    }
    return ok();
}

static runtime::DeploySpec spec(std::vector<std::pair<std::string, std::string>> env, int core = -1, std::vector<std::string> topics = {}) {
    runtime::DeploySpec s;
    s.env = std::move(env);
    s.env.push_back({"HOSTNAME", "corespin"});
    s.core = core;
    s.event_topics = std::move(topics);
    s.gas_budget_per_call = 0;   // ticks of SPIN_MS milliseconds
    return s;
}

// On a board with only one interpreter, a throttled Pod must give other
// Pods a turn. Its queued events stay ordered, including the one that
// switches the busy loop off. Exercise both kinds of event dispatcher.
static void test_cpu_sharing(runtime::WasmRuntime& rt, const std::vector<uint8_t>& wasm) {
    const std::string limited = "default/limited", peer = "default/peer";
    auto noisy = spec({{"SPIN_MS", "80"}}, 0, {"limited.in"});
    noisy.cpu_limit_milli = 100;
    k32test::deploy(rt, peer, wasm, 65536, "", spec({}, 0, {"peer.in"}));
    k32test::deploy(rt, limited, wasm, 65536, "", noisy);
    auto& host = AppPodHost::instance();
    assert(wait_for([&] {
        if (!host.worker_count()) host.tick(limited, 0);
        auto res = k32test::call_pod(limited, "/stats");
        if (res.status != 429) return false;
        assert(res.ended && res.body.find("cpu_throttled") != std::string::npos);
        assert(res.headers.find("Retry-After: ") != std::string::npos);
        return true;
    }, 3000));
    auto publish = [](const char* topic, const std::string& text) {
        ipc::ChannelManager::instance().publish("test/driver", topic,
            reinterpret_cast<const uint8_t*>(text.data()), text.size());
    };
    for (auto value : {"spin 0", "1", "2", "3"}) publish("limited.in", value);
    publish("peer.in", "1");
    assert(wait_for([&] { return json_num(stats(peer), "events") == 1; }, 3000));
    assert(wait_for([&] {
        const auto data = stats(limited);
        return json_num(data, "events") == 3 && json_num(data, "disorder") == 0;
    }, 5000));
    assert(rt.terminate(limited));
    assert(rt.terminate(peer));
}

// Both workers must reach a service call from inside their first tick
// before either call can finish. A single worker cannot pass this barrier,
// regardless of how much CPU time the test process gets on the host.
static int32_t rendezvous(const runtime::ServiceCallRequest& req, runtime::BufferResponseSink& sink) {
    static std::mutex mu;
    static std::condition_variable cv;
    static unsigned arrived = 0;
    std::unique_lock<std::mutex> lock(mu);
    assert(req.caller_pod == "default/par-a" || req.caller_pod == "default/par-b");
    arrived |= (req.caller_pod == "default/par-a") ? 1 : 2;
    cv.notify_all();
    assert(cv.wait_for(lock, std::chrono::milliseconds(req.timeout_ms), [] { return arrived == 3; }));
    sink.begin(200, "");
    sink.end();
    return 200;
}

static void test_parallel(runtime::WasmRuntime& rt, const std::vector<uint8_t>& wasm) {
    std::cout << "=== two busy pods on two workers ===" << std::endl;
    for (int core = 0; core < 2; ++core) {
        const std::string pod = core ? "default/par-b" : "default/par-a";
        k32test::deploy(rt, pod, wasm, 65536, "\"SERVICE_CALL\"",
                        spec({{"SPIN_MS", "100"}, {"CALL", "http://rendezvous/tick"}}, core));
        assert(AppPodHost::instance().pod_core(pod) == core);
    }
    assert(wait_for([] { return json_num(stats("default/par-a"), "calls_ok") >= 16 &&
                               json_num(stats("default/par-b"), "calls_ok") >= 16; }, 10000));
    assert(rt.terminate("default/par-a"));
    assert(rt.terminate("default/par-b"));
}

// Two pods placed by load on one worker become busy: the balance moves one
// of them to the idle worker
static void test_balance(runtime::WasmRuntime& rt, const std::vector<uint8_t>& wasm) {
    std::cout << "=== the balance moves a busy pod ===" << std::endl;
    // Placed in turn once no pod has been busy for a window: w, x on one
    // worker, y, z on the other
    osal::Thread::sleep_ms(2 * AppPodHost::kBalanceWindowMs + 200);
    const char* pods[] = {"default/bal-w", "default/bal-y", "default/bal-x", "default/bal-z"};
    for (const char* p : pods) k32test::deploy(rt, p, wasm, 65536, "", spec({}, -1, {"bal." + std::string(p + 12)}));
    const int core_w = AppPodHost::instance().pod_core("default/bal-w");
    assert(core_w >= 0 && AppPodHost::instance().pod_core("default/bal-x") == core_w);
    assert(AppPodHost::instance().pod_core("default/bal-y") != core_w);
    // w and x get busy
    auto& ch = ipc::ChannelManager::instance();
    const std::string spin = "spin 60";
    assert(wait_for([&] {
        ch.publish("test/driver", "bal.w", reinterpret_cast<const uint8_t*>(spin.data()), spin.size());
        ch.publish("test/driver", "bal.x", reinterpret_cast<const uint8_t*>(spin.data()), spin.size());
        return json_num(stats("default/bal-w"), "ticks") > 0 && json_num(stats("default/bal-x"), "ticks") > 0;
    }, 3000));
    assert(wait_for([&] { return AppPodHost::instance().pod_core("default/bal-w") != AppPodHost::instance().pod_core("default/bal-x"); },
                    3 * AppPodHost::kBalanceWindowMs + 2000));
    std::cout << "w on core " << AppPodHost::instance().pod_core("default/bal-w") << ", x on core "
              << AppPodHost::instance().pod_core("default/bal-x") << std::endl;
    // Events still reach both, in order, from the workers they are on now
    for (int i = 1; i <= 60; ++i) {
        const std::string n = std::to_string(i);
        ch.publish("test/driver", "bal.w", reinterpret_cast<const uint8_t*>(n.data()), n.size());
        ch.publish("test/driver", "bal.x", reinterpret_cast<const uint8_t*>(n.data()), n.size());
        osal::Thread::sleep_ms(15);
    }
    assert(wait_for([] { return json_num(stats("default/bal-w"), "events") >= 40 && json_num(stats("default/bal-x"), "events") >= 40; }, 5000));
    osal::Thread::sleep_ms(300);
    const std::string sw = stats("default/bal-w"), sx = stats("default/bal-x");
    std::cout << "w: " << json_num(sw, "events") << " events, x: " << json_num(sx, "events") << " events" << std::endl;
    assert(json_num(sw, "disorder") == 0 && json_num(sx, "disorder") == 0);
    for (const char* p : pods) assert(rt.terminate(p));
}

// A pod that calls another in-process from its ticks: the callee joins the
// caller's worker and stays with it
static void test_calls(runtime::WasmRuntime& rt, const std::vector<uint8_t>& wasm) {
    std::cout << "=== in-process calls keep two pods on one worker ===" << std::endl;
    // No pods and no load: f and e are placed on different workers
    osal::Thread::sleep_ms(2 * AppPodHost::kBalanceWindowMs + 200);
    k32test::deploy(rt, "default/call-f", wasm, 65536);
    const int placed = AppPodHost::instance().pod_core("default/call-f");
    k32test::deploy(rt, "default/call-e", wasm, 65536, "\"SERVICE_CALL\"", spec({{"SPIN_MS", "20"}, {"CALL", "http://call-f/x"}}));
    assert(wait_for([] { return json_num(stats("default/call-e"), "calls_ok") >= 5; }, 5000));
    assert(AppPodHost::instance().pod_core("default/call-e") == AppPodHost::instance().pod_core("default/call-f"));
    assert(AppPodHost::instance().pod_core("default/call-f") != placed);   // the callee followed its caller
    assert(json_num(stats("default/call-f"), "calls_in") >= 5);
    // Through more than one balance window
    osal::Thread::sleep_ms(2 * AppPodHost::kBalanceWindowMs + 500);
    assert(AppPodHost::instance().pod_core("default/call-e") == AppPodHost::instance().pod_core("default/call-f"));
    assert(rt.terminate("default/call-e"));
    assert(rt.terminate("default/call-f"));
}

// The stack of a worker that runs the interpreter comes from the pod block,
// as on a board with PSRAM: allocatable memory leaves it out
static void test_system_stack() {
    std::cout << "=== a worker stack from the pod block ===" << std::endl;
    kube32_pool_reserve_external(1284 * 1024);
    size_t before = 0, after = 0;
    kube32_pool_node_room(&before, nullptr);
    const size_t free_before = kube32_pool_available(nullptr);
    void* stack = kube32_pool_system_alloc(68 * 1024);
    assert(stack);
    kube32_pool_node_room(&after, nullptr);
    assert(before - after == 68 * 1024 && kube32_pool_system_bytes() == 68 * 1024);
    assert(kube32_pool_available(nullptr) + 68 * 1024 <= free_before);
}

int main() {
    test_system_stack();
    const std::vector<uint8_t> wasm = corespin();
    // In-process Service calls: http://<pod name>/<path> reaches pod default/<pod name>
    runtime::AppPlatformHooks hooks;
    hooks.service_call = [](const runtime::ServiceCallRequest& req, runtime::BufferResponseSink& sink) -> int32_t {
        if (req.url == "http://rendezvous/tick") return rendezvous(req, sink);
        const std::string url(req.url);
        const size_t host = url.find("//") + 2, path = url.find('/', host);
        runtime::AppRequest r;
        r.method = req.method;
        r.path_and_query = std::string_view(req.url).substr(path);
        r.body = req.body;
        r.call_chain = req.call_chain;
        return AppPodHost::instance().call_nested("default/" + url.substr(host, path - host), r, sink, req.timeout_ms);
    };
    runtime::set_app_platform_hooks(hooks);
    auto& ch = ipc::ChannelManager::instance();
    assert(ch.init(0, 7471));
    assert(ch.start_background(60000, 262144, false));

    // A worker without PSRAM uses a separate event thread. Shutdown must
    // finish even while that thread is waiting on a live subscription.
    {
        runtime::WasmRuntime single;
        test_cpu_sharing(single, wasm);
        const std::string id = "default/single";
        k32test::deploy(single, id, wasm, 65536, "", spec({}, -1, {"single.in"}));
        const uint8_t seq = '1';
        ch.publish("test/driver", "single.in", &seq, 1);
        assert(wait_for([&] { return json_num(stats(id), "events") == 1; }, 3000));
        AppPodHost::instance().stop_workers();
        assert(single.terminate(id));
    }

    std::vector<runtime::PodWorkerOptions> workers(2);
    workers[0].core = 1;
    workers[1].core = 0;
    assert(AppPodHost::instance().start_workers(workers) == 2);
    assert(AppPodHost::instance().worker_count() == 2);

    runtime::WasmRuntime rt;
    test_cpu_sharing(rt, wasm);
    test_parallel(rt, wasm);
    test_balance(rt, wasm);
    test_calls(rt, wasm);

    {
        runtime::WasmRuntime temporary;
        k32test::deploy(temporary, "default/last", wasm, 65536, "", spec({}));
        assert(AppPodHost::instance().has_pod("default/last"));
        std::string why;
        assert(!temporary.deploy_workload_ex("default/last", wasm.data(), wasm.size(), spec({}), why));
        assert(!why.empty() && AppPodHost::instance().has_pod("default/last"));
    }
    assert(!AppPodHost::instance().has_pod("default/last"));

    AppPodHost::instance().stop_workers();
    assert(AppPodHost::instance().worker_count() == 0);
    ch.shutdown();
    std::cout << "All pod worker tests passed" << std::endl;
    return 0;
}
