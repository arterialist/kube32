// Exercise the public apps/v1 API, real controller clocks, and flash recovery.
#include "api_test_cluster.hpp"
#include "controller/deployment_controller.hpp"
#include "controller/disruption_budget.hpp"
#include "models/deployment.hpp"
#include "models/finalizers.hpp"

using namespace kube32;
using namespace kube32::test;
using controller::DeploymentController;

namespace {
const std::string sets = "/apis/apps/v1/namespaces/default/replicasets";
const std::string item = sets + "/edge";
const std::string scale = item + "/scale";
const std::string pods = "/api/v1/namespaces/default/pods";
const std::string prefix = "/registry/pods/default/";
const std::string manifest = R"({"metadata":{"name":"edge"},"status":{"replicas":99},
  "spec":{"selector":{"matchExpressions":[{"key":"role","operator":"In","values":["relay","meter"]}]},
  "template":{"metadata":{"labels":{"role":"relay","track":"v1"}},
  "spec":{"containers":[{"name":"echo","image":"embedded/echo"}]}}}})";
const std::string orphan = R"({"propagationPolicy":"Orphan"})";
const std::string foreground = R"({"propagationPolicy":"Foreground"})";

std::string uid(const JsonValue& doc) { return doc.get("metadata")->get_string("uid"); }
JsonValue status(Cluster& c) { return *c.ok(HttpMethod::Get, item + "/status").get("status"); }
JsonValue first(Cluster& c) { return c.ok(HttpMethod::Get, pods).get("items")->items().at(0); }

void admission() {
    Cluster c;
    auto preview = c.ok(HttpMethod::Post, sets + "?dryRun=All", manifest);
    assert(preview.get("spec")->get_int("replicas") == 1);
    assert(c.call(HttpMethod::Get, item).status_code == 404);
    for (const char* bad : {
        R"({"metadata":{"name":"bad..name"}})", R"({"metadata":{"finalizers":["kube32.io/orphan-replicas"]}})",
        R"({"spec":{"selector":null}})", R"({"spec":{"selector":{"matchExpressions":[]}}})",
        R"({"spec":{"replicas":-1}})", R"({"spec":{"replicas":2147483648}})", R"({"spec":{"replicas":0.2}})",
        R"({"spec":{"minReadySeconds":"1"}})", R"({"spec":{"template":{"metadata":{"labels":{"role":"other"}}}}})",
        R"({"spec":{"template":{"spec":{"restartPolicy":"Never"}}}})",
        R"({"spec":{"template":{"spec":{"activeDeadlineSeconds":60}}}})",
        R"({"spec":{"template":{"metadata":{"annotations":{"controller.kubernetes.io/pod-deletion-cost":"2147483648"}}}}})"
    }) {
        auto doc = parse(manifest);
        models::merge_json(doc, parse(bad));
        auto reply = c.call(HttpMethod::Post, sets, doc.to_string());
        if (reply.status_code != 422) std::cerr << bad << " -> " << reply.body << "\n";
        assert(reply.status_code == 422);
    }
    auto created = c.ok(HttpMethod::Post, sets, manifest);
    assert(!created.get("status") || !created.get("status")->get_int("replicas"));
    assert(c.call(HttpMethod::Patch, item + "/status", "{}").status_code == 405);
    assert(c.call(HttpMethod::Patch, item,
        R"({"spec":{"selector":{"matchExpressions":[{"key":"role","operator":"Exists"}]}}})").status_code == 422);
    auto current = c.ok(HttpMethod::Get, scale);
    assert(current.get_string("kind") == "Scale" && uid(current) == uid(created));
    assert(current.get("status")->get_string("selector").find("role in (") != std::string::npos);
    auto scaled = c.ok(HttpMethod::Patch, scale + "?dryRun=All", R"({"spec":{"replicas":2}})");
    assert(scaled.get("spec")->get_int("replicas") == 2);
    assert(c.ok(HttpMethod::Get, scale).get("spec")->get_int("replicas") == 1);
    assert(c.call(HttpMethod::Patch, scale, R"({"metadata":{"uid":"stale"},"spec":{"replicas":0}})").status_code == 409);
    c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":2}})");
    assert(c.call(HttpMethod::Put, scale, current.to_string()).status_code == 409);
    for (auto* options : {R"({"propagationPolicy":"Other"})", R"({"orphanDependents":"no"})",
                          R"({"propagationPolicy":"Orphan","orphanDependents":true})"})
        assert(c.call(HttpMethod::Delete, item, options).status_code == 422);
    assert(c.call(HttpMethod::Delete, item + "?dryRun=All", orphan).status_code == 202);
    assert(!models::deleting(c.ok(HttpMethod::Get, item).get("metadata")));
}

void lifecycle() {
    Cluster c;
    DeploymentController dc(*c.store);
    auto set = c.ok(HttpMethod::Post, sets, manifest);
    c.ok(HttpMethod::Patch, item, R"({"spec":{"minReadySeconds":1}})");
    auto pod = c.ok(HttpMethod::Post, pods, R"({"metadata":{"name":"kept","labels":{"role":"meter"},
        "ownerReferences":[{"apiVersion":"v1","kind":"ConfigMap","name":"env","uid":"config"}]},
        "spec":{"containers":[{"name":"echo","image":"embedded/echo"}]}})");
    const std::string kept = pods + "/kept";
    auto foreign = c.ok(HttpMethod::Post, pods, R"({"metadata":{"name":"foreign","labels":{"role":"meter"},
        "ownerReferences":[{"apiVersion":"batch/v1","kind":"Job","name":"batch","controller":true,"uid":"job"}]},
        "spec":{"containers":[{"name":"echo","image":"embedded/echo"}]}})");
    c.ok(HttpMethod::Post, "/api/v1/namespaces", R"({"metadata":{"name":"other"}})");
    const std::string other = "/api/v1/namespaces/other/pods";
    c.ok(HttpMethod::Post, other, R"({"metadata":{"name":"remote","labels":{"role":"meter"}},
        "spec":{"containers":[{"name":"echo","image":"embedded/echo"}]}})");
    dc.reconcile_at(0);
    auto adopted = c.ok(HttpMethod::Get, kept);
    assert(uid(pod) == uid(adopted) && models::has_owner(adopted, "ReplicaSet", uid(set)));
    assert(adopted.get("metadata")->get("ownerReferences")->items().size() == 2);
    assert(c.count(prefix) == 2 && status(c).get_int("replicas") == 1 && !status(c).get_int("fullyLabeledReplicas"));
    c.ok(HttpMethod::Patch, kept + "/status", R"({"status":{"phase":"Running","conditions":[
        {"type":"Ready","status":"True","lastTransitionTime":"2026-01-01T00:00:00Z"}]}})");
    dc.reconcile_at(1000);
    dc.reconcile_at(1999);
    assert(status(c).get_int("readyReplicas") == 1 && !status(c).get_int("availableReplicas"));
    dc.reconcile_at(2000);
    assert(status(c).get_int("availableReplicas") == 1 && status(c).get_int("observedGeneration") == 2);
    const auto version = c.store->current_version();
    dc.reconcile_at(3000);
    assert(c.store->current_version() == version);
    c.ok(HttpMethod::Patch, item, R"({"spec":{"template":{"metadata":{"labels":{"track":"v2"}}}}})");
    dc.reconcile_at(4000);
    assert(uid(c.ok(HttpMethod::Get, kept)) == uid(pod));
    c.ok(HttpMethod::Patch, kept, R"({"metadata":{"labels":{"role":"debug"}}})");
    dc.reconcile_at(5000);
    auto debug = c.ok(HttpMethod::Get, kept);
    auto* refs = debug.get("metadata")->get("ownerReferences");
    assert(refs && refs->items().size() == 1 && refs->items()[0].get_string("uid") == "config");
    assert(c.count(prefix) == 3 && status(c).get_int("fullyLabeledReplicas") == 1);
    auto fresh = c.ok(HttpMethod::Get, pods + "?labelSelector=track%3Dv2");
    auto& fresh_pod = fresh.get("items")->items().at(0);
    assert(models::has_owner(fresh_pod, "ReplicaSet", uid(set)));
    assert(!fresh_pod.get("metadata")->get("labels")->get("pod-template-hash"));
    c.ok(HttpMethod::Delete, item);
    auto replacement = c.ok(HttpMethod::Post, sets, manifest);
    assert(uid(replacement) != uid(set));
    dc.reconcile();
    assert(c.count(prefix) == 3);
    assert(!c.present(prefix + fresh_pod.get("metadata")->get_string("name")));
    assert(uid(c.ok(HttpMethod::Get, kept)) == uid(pod));
    assert(uid(c.ok(HttpMethod::Get, pods + "/foreign")) == uid(foreign));
    assert(!c.ok(HttpMethod::Get, other + "/remote").get("metadata")->get("ownerReferences"));
}

void recovery() {
    storage::RamFlashRegion flash(128 * 4096);
    std::string first_uid, kept, name;
    {
        Cluster c(&flash);
        controller::DeploymentControllerConfig cfg;
        cfg.max_changes_per_deployment = 1;
        DeploymentController dc(*c.store, nullptr, cfg);
        first_uid = uid(c.ok(HttpMethod::Post, sets, manifest));
        c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":2}})");
        dc.reconcile();
        assert(c.count(prefix) == 1);
        dc.reconcile();
        assert(c.count(prefix) == 2);
        auto pod = first(c);
        kept = uid(pod);
        name = pod.get("metadata")->get_string("name");
        assert(c.call(HttpMethod::Delete, item, orphan).status_code == 202);
        dc.reconcile();
        auto pending = c.ok(HttpMethod::Get, item);
        assert(models::has_finalizer(pending.get("metadata"), models::kOrphanReplicas));
        int owned = 0;
        auto list = c.ok(HttpMethod::Get, pods);
        for (auto& p : list.get("items")->items()) owned += models::has_owner(p, "ReplicaSet", first_uid);
        assert(owned == 1);
        assert(c.call(HttpMethod::Patch, item, R"({"metadata":{"finalizers":[]}})").status_code == 422);
        assert(c.store->commit().ok());
    }
    {
        Cluster c(&flash);
        DeploymentController dc(*c.store);
        // A retry with different DeleteOptions cannot change a durable decision.
        assert(c.call(HttpMethod::Delete, item, foreground).status_code == 202);
        dc.reconcile();
        assert(c.call(HttpMethod::Get, item).status_code == 404 && c.count(prefix) == 2);
        auto list = c.ok(HttpMethod::Get, pods);
        for (auto& p : list.get("items")->items()) assert(!p.get("metadata")->get("ownerReferences"));
        auto replacement = c.ok(HttpMethod::Post, sets, manifest);
        c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":2}})");
        assert(uid(replacement) != first_uid);
        dc.reconcile();
        auto pod = c.ok(HttpMethod::Get, pods + "/" + name);
        assert(uid(pod) == kept && models::has_owner(pod, "ReplicaSet", uid(replacement)));
        c.ok(HttpMethod::Patch, pods + "/" + name, R"({"metadata":{"finalizers":["test.example.com/hold"]}})");
        assert(c.call(HttpMethod::Delete, item, foreground).status_code == 202);
        dc.reconcile();
        dc.reconcile();
        assert(c.count(prefix) == 1 && models::deleting(first(c).get("metadata")));
        assert(models::has_finalizer(c.ok(HttpMethod::Get, item).get("metadata"), models::kDeleteReplicas));
        assert(c.store->commit().ok());
    }
    Cluster c(&flash);
    DeploymentController dc(*c.store);
    dc.reconcile();
    assert(c.count(prefix) == 1 && c.call(HttpMethod::Post, sets, manifest).status_code == 409);
    assert(c.call(HttpMethod::Patch, pods + "/" + name, R"({"metadata":{"finalizers":[]}})").status_code == 200);
    dc.reconcile();
    assert(!c.count(prefix) && c.call(HttpMethod::Get, item).status_code == 404);
}

void scale_down() {
    Cluster c;
    DeploymentController dc(*c.store);
    auto set = c.ok(HttpMethod::Post, sets, manifest);
    c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":2}})");
    // Both boards run several replicas, with the two newest on the same board.
    // Each removal should recompute crowding, preserving service on each board.
    for (int i = 1; i <= 6; ++i) {
        auto name = "meter-" + std::to_string(i);
        auto node = i <= 3 ? "a" : "b";
        auto cost = i == 1 ? "100" : i == 2 ? "-1" : "0";
        auto body = R"({"metadata":{"name":")" + name + R"(","labels":{"role":"meter"},
            "annotations":{"controller.kubernetes.io/pod-deletion-cost":")" + cost + R"("}},
            "spec":{"nodeName":")" + node + R"(","containers":[{"name":"echo","image":"embedded/echo"}]}})";
        c.ok(HttpMethod::Post, pods, body);
        c.ok(HttpMethod::Patch, pods + "/" + name + "/status", R"({"status":{"phase":"Running",
          "conditions":[{"type":"Ready","status":"True","lastTransitionTime":"2026-02-01T00:00:00Z"}]}})");
    }
    dc.reconcile();
    dc.reconcile();
    auto st = status(c);
    assert(st.get_int("replicas") == 2 && st.get_int("terminatingReplicas") == 4 && st.get_int("availableReplicas") == 2);
    auto list = c.ok(HttpMethod::Get, pods);
    std::string boards;
    for (auto& p : list.get("items")->items()) {
        assert(models::has_owner(p, "ReplicaSet", uid(set)));
        if (!models::deleting(p.get("metadata"))) boards += p.get("spec")->get_string("nodeName");
    }
    assert(boards == "ab" || boards == "ba");
    assert(!models::deleting(c.ok(HttpMethod::Get, pods + "/meter-1").get("metadata")));
    assert(models::deleting(c.ok(HttpMethod::Get, pods + "/meter-2").get("metadata")));
    // Releasing hardware is asynchronous. Reversing the scale operation
    // before stop acknowledgements must not overcommit those resources.
    c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":5}})");
    dc.reconcile();
    assert(c.count(prefix) == 6);
}

void quota_and_budget() {
    Cluster c;
    DeploymentController dc(*c.store);
    const std::string quotas = "/api/v1/namespaces/default/resourcequotas";
    const std::string budgets = "/apis/policy/v1/namespaces/default/poddisruptionbudgets";
    c.ok(HttpMethod::Post, quotas, R"({"metadata":{"name":"cap"},"spec":{"hard":{"pods":"1"}}})");
    c.ok(HttpMethod::Post, sets, manifest);
    c.ok(HttpMethod::Post, budgets, R"({"metadata":{"name":"limit"},"spec":{"maxUnavailable":1,
           "selector":{"matchLabels":{"role":"relay"}}}})");
    c.ok(HttpMethod::Patch, scale, R"({"spec":{"replicas":3}})");
    dc.reconcile();
    auto st = status(c);
    assert(st.get_int("replicas") == 1);
    auto& failure = st.get("conditions")->items().at(0);
    assert(failure.get_string("type") == "ReplicaFailure" && failure.get_string("reason") == "FailedCreate");
    assert(controller::reconcile_disruption_budgets(*c.store));
    auto budget = c.ok(HttpMethod::Get, budgets + "/limit");
    assert(budget.get("status")->get_int("expectedPods") == 3 && budget.get("status")->get_int("desiredHealthy") == 2);
    c.ok(HttpMethod::Delete, quotas + "/cap");
    dc.reconcile();
    assert(c.count(prefix) == 3 && !status(c).get("conditions"));
    const auto dead = first(c);
    const auto name = dead.get("metadata")->get_string("name");
    c.ok(HttpMethod::Patch, pods + "/" + name + "/status", R"({"status":{"phase":"Failed"}})");
    dc.reconcile_at(10000);
    assert(status(c).get_int("replicas") == 2);
    dc.reconcile_at(11999);
    assert(uid(c.ok(HttpMethod::Get, pods + "/" + name)) == uid(dead));
    dc.reconcile_at(12000);
    assert(!c.present(prefix + name) && c.count(prefix) == 3 && !status(c).get("conditions"));
}

} // namespace

int main() {
    admission();
    lifecycle();
    recovery();
    scale_down();
    quota_and_budget();
    std::cout << "ReplicaSet admission, adoption, scale, availability, deletion and journal recovery passed\n";
}
