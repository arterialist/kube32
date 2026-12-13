// Deterministic controller clocks with the real storage, API, and metrics registry.
#include "api/route_handler.hpp"
#include "controller/autoscaler.hpp"
#include "mem/monotonic_arena.hpp"
#include "storage/persist_policy.hpp"

#include <cassert>
#include <iostream>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string collection = "/apis/autoscaling/v2/namespaces/default/horizontalpodautoscalers";
const std::string hpa = collection + "/edge";
const std::string target = "/registry/deployments/default/stream";
const std::string policy = R"({"metadata":{"name":"edge"},"status":{"desiredReplicas":42},
 "spec":{"scaleTargetRef":{"kind":"Deployment","name":"stream"},"maxReplicas":20}})";
const std::string instant = R"({"behavior":{"scaleDown":{"stabilizationWindowSeconds":0}}})";
const std::string both = R"({"metrics":[
 {"type":"Resource","resource":{"name":"cpu","target":{"type":"Utilization","averageUtilization":50}}},
 {"type":"Resource","resource":{"name":"memory","target":{"type":"AverageValue","averageValue":"1Ki"}}}],
 "behavior":{"scaleDown":{"stabilizationWindowSeconds":0}}})";

JsonValue parse(const std::string& json) {
    JsonValue doc;
    std::string err;
    if (!models::parse_json(json, doc, err)) {
        std::cerr << json << "\n" << err << "\n";
        assert(false);
    }
    return doc;
}

std::unique_ptr<storage::Store> ram() {
    storage::StoreOptions opts;
    opts.enable_flash_persistence = false;
    return storage::create_radix_store(opts);
}

struct Cluster {
    std::unique_ptr<storage::Store> store{ram()};
    api::RouteHandler api{*store};
    api::EventRecorder events{*store};
    controller::ReconcileTrigger trigger{*store, {}};
    controller::Autoscaler loop;

    api::HttpResponse call(HttpMethod method, const std::string& url, const std::string& body = {}) {
        mem::MonotonicArena scratch;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(url, req.path, req.query_string);
        req.body = body;
        req.content_type = "application/merge-patch+json";
        return api.handle_request(req, scratch);
    }

    int create(const std::string& fields = "{}", const std::string& query = "") {
        auto doc = parse(policy);
        models::merge_json(*doc.get_mut("spec"), parse(fields));
        return call(HttpMethod::Post, collection + query, doc.to_string()).status_code;
    }
    void edit(const std::string& fields) {
        assert(call(HttpMethod::Patch, hpa, R"({"spec":)" + fields + "}").status_code == 200);
    }
    JsonValue get(const std::string& url = hpa) {
        const auto result = call(HttpMethod::Get, url);
        assert(result.status_code == 200);
        return parse(result.body);
    }
    JsonValue status() { return *get(hpa + "/status").get("status"); }
    JsonValue condition(const std::string& type) {
        auto st = status();
        for (const auto& c : st.get("conditions")->items())
            if (c.get_string("type") == type) return c;
        assert(false);
        return {};
    }
    void deploy(int n, const std::string& uid = "stream-uid") {
        const auto doc = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"stream","namespace":"default",
          "generation":1,"uid":")" + uid + R"("},"spec":{"replicas":)" + std::to_string(n) + "}}";
        assert(store->put(target, doc, true).ok());
    }
    JsonValue workload() {
        std::string doc;
        assert(store->get(target, doc).ok());
        return parse(doc);
    }
    int replicas() { return static_cast<int>(workload().get("spec")->get_int("replicas")); }
    void pod(int n, int cpu = 100, bool ready = true, int restarts = 0, const std::string& owner = "stream-uid") {
        const auto id = std::to_string(n);
        auto doc = R"({"metadata":{"name":"p)" + id + R"(","uid":"u)" + id + R"(","ownerReferences":[
           {"kind":"Deployment","apiVersion":"apps/v1","uid":")" + owner + R"(","controller":false},
           {"kind":"ReplicaSet","apiVersion":"apps/v1","uid":"rs","controller":true}]},
           "spec":{"nodeName":"n)" + id + R"(","containers":[{"name":"c","resources":{"requests":{"cpu":")" +
           std::to_string(cpu) + R"(m","memory":"4Ki"}}}]},"status":{"phase":"Running",
           "containerStatuses":[{"restartCount":)" + std::to_string(restarts) +
           R"(}],"conditions":[{"type":"Ready","status":")" + (ready ? "True" : "False") + R"("}]}})";
        assert(store->put("/registry/pods/default/p" + id, doc, true).ok());
    }
    void sample(int n, int cpu, int memory = -1, int restarts = 0, std::string uid = {}) {
        const auto id = std::to_string(n);
        if (uid.empty()) uid = "u" + id;
        auto report = R"({"node":"n)" + id + R"(","window_ms":5000,"pods":[{"name":"p)" + id + '"';
        if (restarts >= 0) report += R"(,"uid":")" + uid + R"(","restartCount":)" + std::to_string(restarts);
        report += R"(,"containers":[{"name":"c")";
        if (cpu >= 0) report += R"(,"cpu_nanocores":)" + std::to_string(cpu * 1000000LL);
        if (memory >= 0) report += R"(,"memory_bytes":)" + std::to_string(memory);
        std::string err;
        assert(api.metrics().ingest(report + "}]}]}", err));
    }
    void at(uint64_t now = 0, uint64_t wall = 1700000000000ULL) {
        loop.reconcile(*store, &api.metrics(), events, trigger, now, wall ? wall + now : 0);
    }
};

void admission() {
    Cluster c;
    assert(c.create("{}", "?dryRun=All") == 201);
    assert(c.call(HttpMethod::Get, hpa).status_code == 404);
    for (const auto* bad : {
        R"({"maxReplicas":null})", R"({"minReplicas":0})", R"({"maxReplicas":0.5})", R"({"minReplicas":21})",
        R"({"scaleTargetRef":{"kind":"DaemonSet"}})", R"({"scaleTargetRef":{"apiVersion":"apps/v2"}})",
        R"({"scaleTargetRef":{"name":"../other"}})", R"({"scaleTargetRef":{"namespace":"other"}})",
        R"({"scaleTargetRef":{"name":"a..b"}})", R"({"scaleTargetRef":{"apiVersion":3}})",
        R"({"metrics":[{"type":"External"}]})",
        R"({"metrics":[{"type":"Resource","resource":{"name":"cpu","target":{"type":"AverageValue","averageValue":"0.3m"}}}]})",
        R"({"metrics":[{"type":"Resource","resource":{"name":"cpu","target":{"type":"Utilization","averageUtilization":0}}}]})",
        R"({"metrics":[{"type":"Resource","resource":{"name":"memory","target":{"type":"AverageValue","averageValue":"-1"}}}]})",
        R"({"behavior":{"scaleUp":{"policies":[]}}})", R"({"behavior":{"scaleDown":{"selectPolicy":"Any"}}})",
        R"({"behavior":{"scaleUp":{"stabilizationWindowSeconds":3601}}})", R"({"behavior":{"scaleDown":{"tolerance":"-0.1"}}})",
        R"({"behavior":{"scaleUp":{"policies":[{"type":"Pods","value":1,"periodSeconds":1801}]}}})"
    }) assert(c.create(bad) == 422);
    assert(c.create() == 201);
    auto doc = c.get();
    assert(!doc.get("status"));
    const auto* spec = doc.get("spec");
    assert(spec->get_int("minReplicas") == 1);
    assert(spec->get("scaleTargetRef")->get_string("apiVersion") == "apps/v1");
    assert(spec->get("metrics")->items()[0].get("resource")->get("target")->get_int("averageUtilization") == 80);
    assert(c.call(HttpMethod::Patch, hpa, R"({"spec":{"minReplicas":-1}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, hpa + "/status", "{}").status_code == 405);
    c.at();
    assert(c.condition("AbleToScale").get_string("reason") == "FailedGetScale");
    const auto version = c.store->current_version();
    c.at(15000);
    assert(c.store->current_version() == version);
    c.edit(R"({"maxReplicas":5})");
    assert(c.get().get("metadata")->get_int("generation") == 2);
    assert(c.status().get_int("observedGeneration") == 1);
    assert(c.call(HttpMethod::Patch, hpa, R"({"status":{"desiredReplicas":42}})").status_code == 200);
    assert(c.status().get_int("desiredReplicas") == 0);
    const std::string key = std::string(models::kAutoscalers) + "default/edge";
    assert(storage::persist_class(key) == storage::PersistClass::Deferred);
    const auto original = storage::durable_fingerprint(key, doc.to_string());
    doc.set("status", c.status());
    assert(storage::durable_fingerprint(key, doc.to_string()) == original);
    assert(storage::durable_fingerprint(key, c.get().to_string()) != original);
}

void replica_sets() {
    Cluster c;
    const std::string path = "/registry/replicasets/default/stream";
    const std::string scale = "/apis/apps/v1/namespaces/default/replicasets/stream/scale";
    auto set = parse(R"({"apiVersion":"apps/v1","kind":"ReplicaSet","metadata":{"name":"stream",
       "namespace":"default","generation":1,"uid":"rs"},"spec":{"replicas":1}})");
    assert(c.store->put(path, set.to_string(), true).ok());
    assert(c.create(R"({"scaleTargetRef":{"kind":"ReplicaSet"}})") == 201);
    c.pod(1);
    // Standalone Pods have just one controller, with no Deployment link.
    std::string raw;
    const std::string key = "/registry/pods/default/p1";
    assert(c.store->get(key, raw).ok());
    auto pod = parse(raw);
    auto& refs = pod.get_mut("metadata")->get_mut("ownerReferences")->mutable_items();
    refs.erase(refs.begin());
    assert(c.store->put(key, pod.to_string(), true).ok());
    c.sample(1, 160);
    c.at();
    assert(c.get(scale).get("spec")->get_int("replicas") == 2);

    // The same path can subsequently point at a protected rollout revision.
    set.get_mut("metadata")->set("uid", models::jstr("new"));
    set.get_mut("metadata")->set("ownerReferences", parse(R"([{"controller":true,"apiVersion":"apps/v1",
          "kind":"Deployment","name":"stream","uid":"parent"}])"));
    assert(c.store->put(path, set.to_string(), true).ok());
    c.edit(R"({"minReplicas":3})");
    c.at(15000);
    assert(c.condition("AbleToScale").get_string("reason") == "FailedGetScale");
    assert(c.get(scale).get("spec")->get_int("replicas") == 1);
}

void identity_and_missing_readings() {
    Cluster c;
    c.deploy(2);
    assert(c.create(instant) == 201);
    c.pod(1);
    c.pod(2, 100, true, 1);
    c.pod(3, 100, true, 0, "unrelated");
    c.sample(3, 900);
    c.sample(1, 900, -1, -1);  // legacy kubelet without an identity
    c.sample(2, 900);          // old incarnation of the container
    c.at();
    assert(c.replicas() == 2 && c.status().get("currentMetrics")->items().empty());
    assert(c.condition("ScalingActive").get_string("reason") == "FailedGetResourceMetric");
    c.sample(1, 900, -1, 0, "stale");
    c.sample(2, 0, -1, 1);
    c.at(15000);
    assert(c.replicas() == 2); // stale UID blocks a decrease
    c.pod(1, 100, false);
    c.sample(1, 900);
    c.at(30000);
    assert(c.replicas() == 2); // NotReady
    c.pod(1);
    c.sample(1, 0);
    c.at(45000);
    assert(c.replicas() == 1);
    assert(c.workload().get("metadata")->get_int("generation") == 2);
    assert(c.status().get_int("currentReplicas") == 2 && c.status().get_int("desiredReplicas") == 1);
    assert(c.events.count() == 1);
    c.deploy(2, "new-uid");
    c.at(60000);
    assert(c.replicas() == 2);  // previous target's Pods do not count
    assert(c.condition("ScalingActive").get_string("status") == "False");
}

void weights_and_tolerance() {
    Cluster c;
    c.deploy(2);
    assert(c.create(instant) == 201);
    c.pod(1, 100);
    c.pod(2, 300);
    c.sample(1, 180);
    c.sample(2, 172);
    c.at();
    // 352m / 400m = 88%, at the upper edge of the 80% target's deadband.
    const auto st = c.status();
    assert(st.get("currentMetrics")->items()[0].get("resource")->get("current")->get_int("averageUtilization") == 88);
    assert(c.replicas() == 2);
    c.sample(2, 173);
    c.at(14999);
    assert(c.replicas() == 2);
    c.at(15000);
    assert(c.replicas() == 3);
    c.at(30000);
    assert(c.replicas() == 3); // do not extrapolate high usage to the missing third Pod
    c.sample(1, 450);
    c.at(45000);
    assert(c.replicas() == 4); // enough reported usage to grow despite a missing sample
}

void two_resources() {
    Cluster c;
    c.deploy(2);
    assert(c.create(both) == 201);
    c.pod(1);
    c.pod(2);
    c.sample(1, -1, 512);
    c.sample(2, -1, 512);
    c.at();
    assert(c.replicas() == 2);
    c.sample(1, -1, 2048);
    c.sample(2, -1, 2048);
    c.at(15000);
    assert(c.replicas() == 4); // a missing CPU metric only blocks a decrease
    for (int i = 1; i <= 4; ++i) {
        c.pod(i);
        c.sample(i, 75, 256);
    }
    c.at(30000);
    assert(c.replicas() == 6);
    assert(c.status().get("currentMetrics")->items().size() == 2);
    for (int i = 1; i <= 6; ++i) {
        c.pod(i, i == 1 ? 0 : 100);
        c.sample(i, 10, 256);
    }
    c.at(45000);
    assert(c.replicas() == 6);
    assert(c.condition("ScalingActive").get_string("message").find("request missing") != std::string::npos);
    c.edit(R"({"metrics":[{"type":"Resource","resource":{"name":"cpu","target":{"type":"AverageValue","averageValue":"40m"}}}]})");
    c.at(60000);
    assert(c.replicas() == 2); // raw values do not require requests
}

void windows_and_history() {
    Cluster c;
    c.deploy(3);
    assert(c.create() == 201);
    for (int i = 1; i <= 3; ++i) {
        c.pod(i);
        c.sample(i, 5);
    }
    c.at(0, 0);
    assert(c.replicas() == 3 && c.condition("AbleToScale").get_string("reason") == "ScaleDownStabilized");
    c.at(285000, 0);
    assert(c.replicas() == 3);
    c.at(300000, 0);
    assert(c.replicas() == 1);
    assert(!c.status().get("lastScaleTime"));
    c.deploy(3);
    c.loop = controller::Autoscaler{};
    c.at(301000);
    assert(c.replicas() == 3); // restart seeds current scale, even without prior UTC
    c.at(316000, 1000);       // wall clock stepped back
    assert(c.replicas() == 3);
    c.at(601000);
    assert(c.replicas() == 1);
    assert(c.status().get("lastScaleTime"));
}

void rate_limits() {
    Cluster c;
    c.deploy(1);
    assert(c.create(R"({"behavior":{"scaleUp":{"selectPolicy":"Min","stabilizationWindowSeconds":15,
        "policies":[{"type":"Pods","value":2,"periodSeconds":45},{"type":"Percent","value":100,"periodSeconds":15}]},
        "scaleDown":{"selectPolicy":"Disabled","stabilizationWindowSeconds":0}}})") == 201);
    c.pod(1);
    c.sample(1, 800);
    c.at();
    assert(c.replicas() == 1);
    c.at(15000);
    assert(c.replicas() == 2 && c.condition("ScalingLimited").get_string("reason") == "ScaleUpLimit");
    c.at(30000);
    assert(c.replicas() == 3);
    c.at(45000);
    assert(c.replicas() == 3);
    c.at(60000);
    assert(c.replicas() == 4);
    for (int i = 1; i <= 4; ++i) {
        c.pod(i);
        c.sample(i, 0);
    }
    c.at(75000);
    assert(c.replicas() == 4 && c.condition("ScalingLimited").get_string("reason") == "ScaleDownLimit");
    c.edit(R"({"behavior":{"scaleDown":{"selectPolicy":"Max","policies":[{"type":"Percent","value":25,"periodSeconds":30}]}}})");
    c.at(90000);
    assert(c.replicas() == 3);
    c.at(105000);
    assert(c.replicas() == 3);
}

void ownership_and_range() {
    Cluster c;
    c.deploy(1);
    assert(c.create(R"({"minReplicas":2,"maxReplicas":4})") == 201);
    auto rival = parse(policy);
    rival.get_mut("metadata")->set("name", parse(R"("rival")"));
    assert(c.call(HttpMethod::Post, collection, rival.to_string()).status_code == 201);
    c.at();
    assert(c.replicas() == 1 && c.condition("ScalingActive").get_string("reason") == "AmbiguousTarget");
    assert(c.call(HttpMethod::Delete, collection + "/rival").status_code == 200);
    c.at(1000);
    assert(c.replicas() == 2);
    c.deploy(10);
    c.at(16000);
    assert(c.replicas() == 4);
    c.deploy(0);
    c.at(31000);
    assert(c.replicas() == 0 && c.condition("ScalingActive").get_string("reason") == "ScalingDisabled");
    assert(c.call(HttpMethod::Delete, hpa).status_code == 200);
    c.deploy(1);
    c.at(46000);
    assert(c.replicas() == 1);
}
} // namespace

int main() {
    admission();
    replica_sets();
    identity_and_missing_readings();
    weights_and_tolerance();
    two_resources();
    windows_and_history();
    rate_limits();
    ownership_and_range();
    std::cout << "Autoscaler admission, current Pod usage, rate policies and stabilization passed\n";
}
