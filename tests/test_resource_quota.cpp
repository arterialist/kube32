// Quota enforcement under contention, across disconnected restarts and
// before a controller's asynchronously published usage catches up.
#include "api_test_cluster.hpp"
#include "controller/resource_quota.hpp"
#include "embedded/embedded_blobs.hpp"
#include "models/resources.hpp"
#include "runtime/image_registry.hpp"

#include <atomic>
#include <thread>

using namespace kube32;
using namespace kube32::test;
using api::HttpMethod;

namespace {
const std::string ns = "/api/v1/namespaces/default/";
const std::string quotas = ns + "resourcequotas";
const std::string pods = ns + "pods";
const std::string claims = ns + "persistentvolumeclaims";

std::string quota(const std::string& hard, const std::string& name = "capacity") {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"hard":{)" + hard + "}}}";
}

std::string pod(const std::string& name, const std::string& limits) {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"containers":[{"name":"sample",)"
           R"("image":"wasm://embedded/echo:v1","resources":{"limits":{)" + limits + "}}}]}}";
}

uint64_t used(Cluster& c, const std::string& resource, const std::string& name = "capacity") {
    assert(controller::reconcile_quotas(*c.store));
    const auto q = c.ok(HttpMethod::Get, quotas + "/" + name);
    const auto* status = q.get("status");
    assert(status && models::json_equal(*status->get("hard"), *q.get("spec")->get("hard")));
    auto n = models::quantity(status->get("used")->get(resource));
    assert(n.valid);
    return n.value;
}

void api_and_counts() {
    Cluster c;
    for (const char* bad : {R"("pods":"-1")", R"("pods":"0.5")", R"("requests.esp32.io/uart":"500m")",
                            R"("limits.esp32.io/gpio":"2")", R"("count/unknown":"1")", R"("cpu":"0.0001")",
                            R"("limits.cpu":"0.1m")", R"("requests.cpu":-1)", R"("ephemeral-storage":"1")",
                            R"("memory":"1e99")", R"("services":null)", R"("services":true)", ""})
        assert(c.call(HttpMethod::Post, quotas, quota(bad)).status_code == 422);
    assert(c.call(HttpMethod::Post, quotas, R"({"metadata":{"name":"q"},"spec":{"hard":{"pods":1},"scopes":["BestEffort"]}})").status_code == 422);
    auto limit = quota(R"("resourcequotas":"1","configmaps":1,"count/secrets":0,"count/jobs.batch":0)");
    c.ok(HttpMethod::Post, quotas + "?dryRun=All", limit);
    assert(!c.count(controller::kQuotaRoot));
    auto added = c.ok(HttpMethod::Post, quotas, limit);
    assert(added.get("status")->get("used")->get_string("resourcequotas") == "1");
    auto path = quotas + "/capacity";
    assert(c.call(HttpMethod::Put, path + "/status", "{}").status_code == 405);
    assert(c.call(HttpMethod::Post, quotas, quota(R"("pods":1)", "more")).status_code == 403);
    const std::string one = R"({"metadata":{"name":"one"}})";
    c.ok(HttpMethod::Post, ns + "configmaps", one);
    const auto revision = c.store->current_version();
    auto blocked = c.call(HttpMethod::Post, ns + "configmaps?dryRun=All", R"({"metadata":{"name":"two"}})");
    assert(blocked.status_code == 403 && parse(blocked.body).get_string("reason") == "Forbidden");
    assert(blocked.body.find("exceeded quota: capacity") != std::string::npos);
    assert(c.call(HttpMethod::Post, ns + "secrets", one).status_code == 403);
    assert(c.store->put("/registry/jobs/default/child", one, false).code == storage::StatusCode::Forbidden);
    assert(c.store->current_version() == revision);
    assert(c.store->put("/registry/jobs/kube-system/child", one, false).ok());
    c.ok(HttpMethod::Patch, ns + "configmaps/one", R"({"data":{"a":"b"}})");
    c.ok(HttpMethod::Patch, path, R"({"status":{"used":{"configmaps":"0"}}})");
    assert(used(c, "configmaps") == 1);
    const auto stable = c.store->current_version();
    assert(used(c, "configmaps") == 1 && c.store->current_version() == stable);
    assert(c.call(HttpMethod::Put, path, added.to_string()).status_code == 409);
    c.ok(HttpMethod::Delete, path);
    assert(!controller::reconcile_quotas(*c.store));
    c.ok(HttpMethod::Post, ns + "secrets", one);
}

void cpu_capacity() {
    Cluster c;
    for (const char* invalid : {R"("cpu":"0.1m")", R"("cpu":"0")", R"("cpu":"invalid")"})
        assert(c.call(HttpMethod::Post, pods, pod("invalid", invalid)).status_code == 422);
    const auto q = c.ok(HttpMethod::Post, quotas,
        quota(R"("cpu":0.6,"requests.cpu":"600m","limits.cpu":"1")"));
    assert(q.get("spec")->get("hard")->get_string("cpu") == "600m");
    auto missing = c.call(HttpMethod::Post, pods, pod("missing", ""));
    assert(missing.status_code == 403 && missing.body.find("must specify") != std::string::npos);
    auto bound = pod("one", R"("cpu":"250m")");
    bound.insert(bound.find("\"containers\""), R"("nodeName":"board",)");
    c.ok(HttpMethod::Post, pods, bound);
    auto resize = [](const char* cpu) {
        return std::string(R"({"spec":{"containers":[{"name":"sample","image":"wasm://embedded/echo:v1",)") +
            R"("resources":{"limits":{"cpu":")" + cpu + R"("}}}]}})";
    };
    c.ok(HttpMethod::Patch, pods + "/one", resize("0.25"));
    assert(c.call(HttpMethod::Patch, pods + "/one", resize("240m")).status_code == 422);
    const std::string next = R"({"metadata":{"name":"two"},"spec":{"containers":[{"name":"second",)"
        R"("image":"wasm://embedded/echo:v1","resources":{"requests":{"cpu":"350m"},"limits":{"cpu":"750m"}}}]}})";
    c.ok(HttpMethod::Post, pods + "?dryRun=All", next);
    auto read = [&] {
        assert(controller::reconcile_quotas(*c.store));
        auto doc = c.ok(HttpMethod::Get, quotas + "/capacity");
        return *doc.get("status")->get("used");
    };
    assert(read().get_string("cpu") == "250m");
    c.ok(HttpMethod::Post, pods, next);
    const auto full = read();
    assert(full.get_string("cpu") == "600m" && full.get_string("requests.cpu") == "600m");
    assert(full.get_string("limits.cpu") == "1");
    auto too_much = c.call(HttpMethod::Post, pods, pod("three", R"("cpu":"1m")"));
    assert(too_much.status_code == 403 && too_much.body.find("cpu=1m") != std::string::npos);
    c.ok(HttpMethod::Patch, pods + "/two/status", R"({"status":{"phase":"Failed"}})");
    c.ok(HttpMethod::Post, pods, pod("three", R"("cpu":"350m")"));
    assert(read().get_string("limits.cpu") == "600m");
}

void workload_capacity() {
    Cluster c;
    c.ok(HttpMethod::Post, quotas, quota(R"("pods":1,"count/pods":2,"limits.memory":"1Mi","requests.memory":"1Mi")"));
    auto failed = c.call(HttpMethod::Post, pods, pod("missing", ""));
    assert(failed.status_code == 403 && failed.body.find("must specify") != std::string::npos);
    auto first = c.ok(HttpMethod::Post, pods, pod("one", R"("memory":"16Ki")"));
    const auto* runtime_budget = first.get("spec")->get("overhead");
    assert(runtime_budget);
    const auto overhead = models::quantity(runtime_budget->get("memory")).value;
    assert(overhead > 0);
    assert(used(c, "requests.memory") == 16384 + overhead && used(c, "limits.memory") == 16384 + overhead);
    assert(used(c, "pods") == 1 && used(c, "count/pods") == 1);
    assert(c.call(HttpMethod::Post, pods, pod("two", R"("memory":"16Ki")")).status_code == 403);
    // Reducing a quota leaves running work intact and permits status updates.
    c.ok(HttpMethod::Patch, quotas + "/capacity", R"({"spec":{"hard":{"pods":"0"}}})");
    c.ok(HttpMethod::Patch, pods + "/one", R"({"metadata":{"labels":{"room":"3"}}})");
    c.ok(HttpMethod::Patch, pods + "/one/status", R"({"status":{"phase":"Succeeded"}})");
    assert(used(c, "pods") == 0 && used(c, "limits.memory") == 0 && used(c, "count/pods") == 1);
    assert(c.call(HttpMethod::Patch, pods + "/one/status", R"({"status":{"phase":"Running"}})").status_code == 403);
    c.ok(HttpMethod::Patch, quotas + "/capacity", R"({"spec":{"hard":{"pods":"1"}}})");
    assert(c.call(HttpMethod::Post, pods, pod("big", R"("memory":"2Mi")")).status_code == 403);
    c.ok(HttpMethod::Post, pods, pod("two", R"("memory":"16Ki")"));
    c.ok(HttpMethod::Patch, pods + "/two/status", R"({"status":{"phase":"Failed"}})");
    assert(used(c, "pods") == 0 && used(c, "count/pods") == 2);
    assert(c.call(HttpMethod::Post, pods, pod("three", R"("memory":"16Ki")")).status_code == 403);
    c.ok(HttpMethod::Delete, pods + "/one");
    c.ok(HttpMethod::Post, pods, pod("three", R"("memory":"16Ki")"));
}

void board_resources() {
    Cluster c;
    c.ok(HttpMethod::Post, pods, pod("sample", R"("esp.io/gpio-5":"1","esp32.io/psram":"16Ki","esp32.io/i2c-bus-0":"1")"));
    // Match old and new prefixes, plus specific and generic requests.
    c.ok(HttpMethod::Post, quotas, quota(R"("requests.esp32.io/gpio":2,"requests.esp.io/psram":"20Ki","requests.esp32.io/i2c":1)"));
    assert(used(c, "requests.esp.io/psram") == 16384 && used(c, "requests.esp32.io/gpio") == 1);
    assert(c.call(HttpMethod::Post, pods, pod("bus", R"("esp.io/i2c":1)")).status_code == 403);
    assert(c.call(HttpMethod::Post, pods, pod("buffer", R"("esp32.io/psram":"8Ki")")).status_code == 403);
    assert(c.call(HttpMethod::Post, pods, pod("parallel", R"("esp32.io/gpio":"2")")).status_code == 403);
    c.ok(HttpMethod::Post, pods, pod("input", R"("esp.io/gpio-input-4":"1")"));
    assert(used(c, "requests.esp32.io/gpio") == 2);
    assert(c.call(HttpMethod::Post, pods, pod("output", R"("esp32.io/gpio-4":"1")")).status_code == 403);
    // An existing Pod cannot be resized past the hard limit by a store writer.
    auto body = pod("sample", R"("esp32.io/gpio":2)");
    assert(c.store->put("/registry/pods/default/sample", body, true).code == storage::StatusCode::Forbidden);
    c.ok(HttpMethod::Post, quotas, quota(R"("requests.esp32.io/adc":0,"requests.esp.io/uart":0,"requests.esp.io/rmt-tx":0)", "other"));
    for (auto kind : {"esp32.io/adc1-channel-5", "esp32.io/uart-2", "esp.io/rmt-tx"})
        assert(c.call(HttpMethod::Post, pods, pod("extra", std::string("\"") + kind + "\":1")).status_code == 403);
    c.ok(HttpMethod::Delete, pods + "/sample");
    c.ok(HttpMethod::Post, pods, pod("output", R"("esp32.io/gpio-5":"1")"));
}

void volume_capacity() {
    Cluster c;
    c.ok(HttpMethod::Post, quotas, quota(R"("requests.storage":"24Ki","persistentvolumeclaims":"4",)"
        R"("kube32-sd.storageclass.storage.k8s.io/persistentvolumeclaims":"1",)"
        R"("kube32-local.storageclass.storage.k8s.io/requests.storage":"16Ki")"));
    auto claim = [&](const std::string& name, const std::string& cls) {
        return c.call(HttpMethod::Post, claims, R"({"metadata":{"name":")" + name + R"("},"spec":{"storageClassName":")" +
            cls + R"(","accessModes":["ReadWriteOnce"],"resources":{"requests":{"storage":"8Ki"}}}})");
    };
    assert(claim("sd", "kube32-sd").status_code == 201);
    assert(claim("another", "kube32-sd").status_code == 403);
    assert(claim("one", "kube32-local").status_code == 201);
    assert(claim("two", "kube32-local").status_code == 201);
    assert(used(c, "requests.storage") == 24576);
    assert(used(c, "kube32-local.storageclass.storage.k8s.io/requests.storage") == 16384);
    assert(claim("three", "kube32-local").status_code == 403);
    c.ok(HttpMethod::Delete, claims + "/sd");
    assert(claim("three", "kube32-local").status_code == 403);
    assert(claim("replacement", "kube32-sd").status_code == 201);
}

void concurrent_and_recovered() {
    storage::RamFlashRegion region(128 * 4096);
    {
        Cluster c(&region);
        c.ok(HttpMethod::Post, quotas, quota(R"("requests.esp32.io/gpio":7)"));
        std::atomic<unsigned> ready{0}, accepted{0};
        std::vector<std::thread> writers;
        for (int i = 0; i < 6; ++i) {
            writers.emplace_back([&, i] {
                ++ready;
                while (ready < 6) std::this_thread::yield();
                for (int j = 0; j < 8; ++j) {
                    const auto name = "unit-" + std::to_string(8 * i + j);
                    const auto body = pod(name, R"("esp32.io/gpio":1)");
                    if (i & 1) {
                        auto result = c.store->put("/registry/pods/default/" + name, body, false);
                        if (result.ok()) ++accepted;
                        else assert(result.code == storage::StatusCode::Forbidden);
                    } else {
                        auto result = c.call(HttpMethod::Post, pods, body);
                        if (result.status_code == 201) ++accepted;
                        else assert(result.status_code == 403);
                    }
                }
            });
        }
        for (auto& w : writers) w.join();
        assert(accepted == 7 && c.count("/registry/pods/default/") == 7);
        // No status reconciliation before the simulated power cut.
        assert(c.store->commit().ok());
    }
    {
        Cluster c(&region);
        assert(c.call(HttpMethod::Post, pods, pod("late", R"("esp.io/gpio-6":1)")).status_code == 403);
        assert(used(c, "requests.esp32.io/gpio") == 7);
        c.ok(HttpMethod::Post, "/api/v1/namespaces", R"({"metadata":{"name":"lab"}})");
        c.ok(HttpMethod::Post, "/api/v1/namespaces/lab/resourcequotas", quota(R"("pods":"0")"));
        c.ok(HttpMethod::Delete, "/api/v1/namespaces/lab");
        c.drain();
        assert(!c.count("/registry/resourcequotas/lab/") && c.count("/registry/resourcequotas/default/") == 1);
    }
}
} // namespace

int main() {
    size_t count = 0;
    const auto* images = embedded::images(count);
    runtime::ImageRegistry::instance().add_all(images, count);
    api_and_counts();
    cpu_capacity();
    workload_capacity();
    board_resources();
    volume_capacity();
    concurrent_and_recovered();
    std::cout << "Namespace quotas, board resources, storage, concurrent admission and recovery passed\n";
}
