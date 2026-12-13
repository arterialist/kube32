// The scheduler and quota evaluator must see exactly the resources the
// client sees in a server-side dry run, including for controller children.
#include "api_test_cluster.hpp"
#include "controller/deployment_controller.hpp"
#include "controller/limit_range.hpp"
#include "controller/workload_controller.hpp"
#include "embedded/embedded_blobs.hpp"
#include "models/resources.hpp"
#include "models/peripherals.hpp"
#include "runtime/image_registry.hpp"

using namespace kube32;
using namespace kube32::test;
using api::HttpMethod;

namespace {

const std::string ns = "/api/v1/namespaces/default/";
const std::string limits = ns + "limitranges";
const std::string pods = ns + "pods";
const std::string claims = ns + "persistentvolumeclaims";
const std::string quotas = ns + "resourcequotas";
const std::string deployments = "/apis/apps/v1/namespaces/default/deployments";
const std::string jobs = "/apis/batch/v1/namespaces/default/jobs";

std::string range(const std::string& items, const std::string& name = "board") {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"limits":[)" + items + "]}}";
}

std::string container(const std::string& name, const std::string& resources = "") {
    return R"({"name":")" + name + R"(","image":"wasm://embedded/echo:v1")" +
           (resources.empty() ? "" : ",\"resources\":{" + resources + "}") + "}";
}

std::string pod(const std::string& name, const std::string& containers = container("echo")) {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"containers":[)" + containers + "]}}";
}

const JsonValue& resources(const JsonValue& doc) {
    auto* spec = doc.get("spec");
    assert(spec && spec->get("containers"));
    const auto& c = spec->get("containers")->items().at(0);
    assert(c.get("resources"));
    return *c.get("resources");
}

void invalid() {
    Cluster c;
    for (auto bad : {"", "null", "{}", R"({"type":"Node","min":{"memory":1}})",
         R"({"type":"Container"})", R"({"type":"Container","max":{"ephemeral-storage":"1"}})",
         R"({"type":"Container","min":{"cpu":"100u"}})", R"({"type":"Container","default":{"cpu":0}})",
         R"({"type":"Container","defaultRequest":{"cpu":"51m"},"max":{"cpu":"50m"}})",
         R"({"type":"Pod","default":{"memory":"32Ki"}})",
         R"({"type":"PersistentVolumeClaim","default":{"storage":"4Ki"}})",
         R"({"type":"Container","min":{"memory":"8Ki"},"max":{"memory":"1Ki"}})",
         R"({"type":"Container","defaultRequest":{"memory":"4Ki"},"default":{"memory":1}})",
         R"({"type":"Container","min":{"memory":"4Ki"},"defaultRequest":{"memory":1}})",
         R"({"type":"Container","max":{"memory":"4Ki"},"default":{"memory":"5Ki"}})",
         R"({"type":"Container","min":{"memory":-1}})", R"({"type":"Container","max":{"memory":0}})",
         R"({"type":"Container","max":{"memory":"4294967296"}})",
         R"({"type":"Container","max":{"esp.io/psram":1,"esp32.io/psram":1}})",
         R"({"type":"Container","default":{"esp.io/psram":1},"defaultRequest":{"esp32.io/psram":0}})",
         R"({"type":"Container","maxLimitRequestRatio":{"memory":"999m"}})",
         R"({"type":"Container","maxLimitRequestRatio":{"memory":"1.0001"}})",
         R"({"type":"Container","default":{"memory":5},"defaultRequest":{"memory":2},"maxLimitRequestRatio":{"memory":2}})",
         R"({"type":"Pod","max":{"memory":100}},{"type":"Pod","min":{"memory":1}})"})
        assert(c.call(HttpMethod::Post, limits, range(bad)).status_code == 422);
    assert(c.count(controller::kLimitRangeRoot) == 0);
}

void defaults_and_bounds() {
    Cluster c;
    auto policy = range(R"({"type":"Container","min":{"memory":"8Ki"},"max":{"memory":"48Ki"},)"
                        R"("defaultRequest":{"memory":"32Ki"},"maxLimitRequestRatio":{"memory":1.5}},)"
                        R"({"type":"Pod","max":{"memory":"80Ki"}})");
    c.ok(HttpMethod::Post, limits + "?dryRun=All", policy);
    assert(!c.count(controller::kLimitRangeRoot));
    auto added = c.ok(HttpMethod::Post, limits, policy);
    const auto& effective = added.get("spec")->get("limits")->items().front();
    assert(effective.get("default")->get_string("memory") == "48Ki");
    assert(effective.get("maxLimitRequestRatio")->get_string("memory") == "1500m");
    c.ok(HttpMethod::Post, quotas, R"({"metadata":{"name":"strict"},"spec":{"hard":{"requests.memory":"256Ki","limits.memory":"256Ki"}}})");
    const auto version = c.store->current_version();
    auto preview = c.ok(HttpMethod::Post, pods + "?dryRun=All", pod("defaulted"));
    assert(c.store->current_version() == version);
    auto created = c.ok(HttpMethod::Post, pods, pod("defaulted"));
    assert(models::json_equal(resources(preview), resources(created)));
    assert(resources(created).get("limits")->get_string("memory") == "48Ki");
    assert(resources(created).get("requests")->get_string("memory") == "32Ki");
    assert(models::json_equal(*preview.get("spec")->get("overhead"), *created.get("spec")->get("overhead")));
    auto custom = c.ok(HttpMethod::Post, pods, pod("custom", container("a", R"("limits":{"memory":"16Ki"})")));
    assert(resources(custom).get("requests")->get_string("memory") == "16Ki");
    auto board = c.ok(HttpMethod::Post, pods + "?dryRun=All", pod("io", container("reader",
        R"("limits":{"esp32.io/gpio-5":"1","esp.io/i2c-bus-0":"1","hardware.kube32.io/ipc":"1"})")));
    const auto* grants = models::grant_list(board.get("spec")->get("containers")->items().front());
    assert(grants && grants->get_string("esp32.io/gpio-5") == "1" && grants->get_string("esp.io/i2c-bus-0") == "1");
    assert(grants->get_string("hardware.kube32.io/ipc") == "1" && grants->get_string("memory") == "32Ki");
    assert(c.call(HttpMethod::Post, pods, pod("explicit", container("reader",
        R"("requests":{},"limits":{"esp32.io/gpio-5":"1"})"))).status_code == 422);
    auto deny = [&](const std::string& data, const std::string& reason) {
        auto rejected = c.call(HttpMethod::Post, pods, pod("invalid", data));
        assert(rejected.status_code == 403 && rejected.body.find(reason) != std::string::npos);
    };
    deny(container("tiny", R"("limits":{"memory":"8191"})"), "minimum");
    deny(container("huge", R"("limits":{"memory":"49Ki"})"), "maximum");
    deny(container("divide", R"("requests":{"memory":32767})"), "maxLimitRequestRatio");
    deny(container("conflict", R"("requests":{"memory":"49Ki"})"), "conflict");
    deny(container("a") + "," + container("b"), "Pod memory");
    // Missing defaults cannot cross the commit boundary if a controller
    // built a Pod before the policy appeared.
    assert(c.store->put("/registry/pods/default/late", pod("late"), false).code == storage::StatusCode::Forbidden);
    c.ok(HttpMethod::Post, ns + "configmaps", R"({"metadata":{"name":"unrelated"}})");
    c.ok(HttpMethod::Post, limits, range(R"({"type":"Pod","max":{"memory":"24Ki"}})", "tight"));
    deny(container("a"), "LimitRange tight");
    c.ok(HttpMethod::Patch, pods + "/defaulted/status", R"({"status":{"phase":"Running"}})");
    c.ok(HttpMethod::Patch, pods + "/defaulted", R"({"metadata":{"labels":{"hot":"yes"}}})");
    assert(c.call(HttpMethod::Patch, pods + "/defaulted", R"({"spec":{"containers":[{"name":"echo","image":"wasm://embedded/echo:v1","resources":{"limits":{"memory":"40Ki"}}}]}})").status_code == 403);
    c.ok(HttpMethod::Delete, limits + "/tight");
    c.ok(HttpMethod::Delete, limits + "/board");
    assert(c.call(HttpMethod::Post, pods, pod("missing")).status_code == 403);
}

void cpu_defaults() {
    Cluster c;
    const auto policy = range(R"({"type":"Container","min":{"cpu":"10m"},"max":{"cpu":"500m"},)"
        R"("defaultRequest":{"cpu":0.1},"default":{"cpu":"200m","memory":"32Ki"},"maxLimitRequestRatio":{"cpu":2}},)"
        R"({"type":"Pod","max":{"cpu":"350m"}})");
    c.ok(HttpMethod::Post, limits, policy);
    c.ok(HttpMethod::Post, quotas, R"({"metadata":{"name":"cpu"},"spec":{"hard":{"requests.cpu":"150m","limits.cpu":"250m"}}})");
    auto created = c.ok(HttpMethod::Post, pods, pod("defaulted"));
    assert(resources(created).get("requests")->get_string("cpu") == "100m");
    assert(resources(created).get("limits")->get_string("cpu") == "200m");
    assert(resources(created).get("requests")->get_string("memory") == "32Ki");
    auto check = [&](const std::string& containers, const std::string& reason) {
        auto r = c.call(HttpMethod::Post, pods + "?dryRun=All", pod("check", containers));
        assert(r.status_code == 403 && r.body.find(reason) != std::string::npos);
    };
    check(container("a", R"("limits":{"cpu":"9m"})"), "10m");
    check(container("a", R"("limits":{"cpu":"501m"})"), "500m");
    check(container("a", R"("requests":{"cpu":"99m"})"), "maxLimitRequestRatio");
    check(container("a") + "," + container("b"), "Pod cpu");
    check(container("a", R"("limits":{"cpu":"51m"})"), "quota");
    auto custom = c.ok(HttpMethod::Post, pods, pod("fits", container("a", R"("limits":{"cpu":"50m"})")));
    assert(resources(custom).get("requests")->get_string("cpu") == "50m");
}

void external_and_storage() {
    Cluster c;
    c.ok(HttpMethod::Post, limits, range(
        R"({"type":"PersistentVolumeClaim","min":{"storage":"1Ki"},"max":{"storage":"8Ki"}},)"
        R"({"type":"Container","min":{"memory":"16Ki"},"default":{"esp.io/psram":"4Ki"}},)"
        R"({"type":"Pod","max":{"esp32.io/psram":"8Ki"}})"));
    auto first = c.ok(HttpMethod::Post, pods, pod("fits"));
    assert(resources(first).get("requests")->get_string("memory") == "16Ki");
    assert(resources(first).get("requests")->get_string("esp32.io/psram") == "4Ki");
    auto custom = c.ok(HttpMethod::Post, pods, pod("legacy", container("a", R"("limits":{"esp.io/psram":"6Ki"})")));
    assert(!resources(custom).get("limits")->get("esp32.io/psram"));
    assert(c.call(HttpMethod::Post, pods, pod("oversized", container("a", R"("requests":{"esp.io/psram":"9Ki"})"))).status_code == 403);
    auto claim = [&](const std::string& size) {
        return c.call(HttpMethod::Post, claims, R"({"metadata":{"name":"flash"},"spec":{"accessModes":["ReadWriteOnce"],)"
            R"("resources":{"requests":{"storage":")" + size + R"("}}}})");
    };
    assert(claim("1023").status_code == 403);
    assert(claim("8193").status_code == 403);
    assert(claim("8Ki").status_code == 201);
}

void controller_children() {
    Cluster c;
    const auto limit = range(R"({"type":"Container","default":{"memory":"32Ki"}})");
    c.ok(HttpMethod::Post, limits, limit);
    c.ok(HttpMethod::Post, quotas, R"({"metadata":{"name":"strict"},"spec":{"hard":{"limits.memory":"1Mi","count/limitranges":"1"}}})");
    assert(c.call(HttpMethod::Post, limits, range(R"({"type":"Container","min":{"memory":1}})", "second")).status_code == 403);
    c.ok(HttpMethod::Post, deployments, R"({"metadata":{"name":"app"},"spec":{"replicas":1,"template":{"spec":{"containers":[)" + container("worker") + "]}}}}");
    c.ok(HttpMethod::Post, jobs, R"({"metadata":{"name":"job"},"spec":{"template":{"spec":{"restartPolicy":"Never","containers":[)" + container("task") + "]}}}}");
    controller::DeploymentController deployment(*c.store);
    controller::WorkloadController workload(*c.store);
    deployment.reconcile();
    workload.reconcile();
    std::vector<std::string> children;
    assert(c.store->list("/registry/pods/default/", children).ok() && children.size() == 2);
    for (const auto& body : children) {
        auto child = parse(body);
        assert(resources(child).get("requests")->get_string("memory") == "32Ki");
        assert(resources(child).get("limits")->get_string("memory") == "32Ki");
        assert(child.get("spec")->get("overhead"));
    }
    auto parent = c.ok(HttpMethod::Get, deployments + "/app");
    assert(!parent.get("spec")->get("template")->get("spec")->get("containers")->items().front().get("resources"));
}
} // namespace

int main() {
    size_t count = 0;
    const auto* images = embedded::images(count);
    runtime::ImageRegistry::instance().add_all(images, count);
    invalid();
    defaults_and_bounds();
    cpu_defaults();
    external_and_storage();
    controller_children();
    std::cout << "LimitRange defaults, memory ratios, PSRAM, storage, quotas and child Pods passed\n";
}
