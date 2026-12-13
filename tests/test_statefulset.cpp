// Stable ordinals on small boards, exercised with explicit controller clocks.
#include "api/route_handler.hpp"
#include "controller/node_lifecycle_controller.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/daemonset.hpp"
#include "models/volume.hpp"
#include "runtime/pod_snapshot.hpp"

#include <cassert>
#include <iostream>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string sets = "/apis/apps/v1/namespaces/default/statefulsets", set = sets + "/peer";
const std::string pods = "/api/v1/namespaces/default/pods/peer-";
const std::string claims = "/api/v1/namespaces/default/persistentvolumeclaims";
const std::string budgets = "/apis/policy/v1/namespaces/default/poddisruptionbudgets";
const std::string base = R"({"metadata":{"name":"peer","uid":"stale","generation":13},"status":{"replicas":99},
  "spec":{"serviceName":"peers","selector":{"matchLabels":{"app":"peer"}},
  "template":{"metadata":{"labels":{"app":"peer"}},"spec":{"terminationGracePeriodSeconds":0,
  "containers":[{"name":"peer","image":"one"}]}}}})";
const std::string v2 = R"({"template":{"spec":{"containers":[{"name":"peer","image":"two"}]}}})";

JsonValue parse(const std::string& json) {
    JsonValue doc;
    std::string error;
    assert(models::parse_json(json, doc, error));
    return doc;
}

std::unique_ptr<storage::Store> ram() {
    storage::StoreOptions options;
    options.enable_flash_persistence = false;
    return storage::create_radix_store(options);
}

struct Cluster {
    std::unique_ptr<storage::Store> store{ram()};
    api::RouteHandler api{*store};
    controller::WorkloadController loop{*store};

    api::HttpResponse call(HttpMethod method, const std::string& url, const std::string& body = {}) {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(url, req.path, req.query_string);
        req.body = body;
        req.content_type = "application/merge-patch+json";
        return api.handle_request(req, arena);
    }

    int create(const std::string& fields = "{}", const std::string& query = "") {
        auto obj = parse(base);
        const auto overrides = parse(fields);
        for (const auto& [k, v] : overrides.members()) obj.get_mut("spec")->set(k, v);
        return call(HttpMethod::Post, sets + query, obj.to_string()).status_code;
    }

    JsonValue get(const std::string& url) {
        auto result = call(HttpMethod::Get, url);
        assert(result.status_code == 200);
        return parse(result.body);
    }
    int patch(const std::string& fields) {
        return call(HttpMethod::Patch, set, R"({"spec":)" + fields + "}").status_code;
    }
    void at(uint64_t now = 0) { loop.reconcile_at(now, 0); }
    JsonValue status() { return *get(set + "/status").get("status"); }
    JsonValue pod(int n) { return get(pods + std::to_string(n)); }
    std::string uid(int n) { return pod(n).get("metadata")->get_string("uid"); }
    bool absent(int n) { return call(HttpMethod::Get, pods + std::to_string(n)).status_code == 404; }
    bool retiring(int n) { return models::deleting(pod(n).get("metadata")); }
    std::string image(int n) { return pod(n).get("spec")->get("containers")->items()[0].get_string("image"); }
    void report(int n, const std::string& phase = "Running", bool ready = true) {
        auto doc = pod(n);
        doc.get_mut("spec")->set("nodeName", parse(R"("board")"));
        doc.set("status", parse(R"({"phase":")" + phase + R"(","conditions":[{"type":"Ready","status":")" +
                               (ready ? "True" : "False") + R"("}]})"));
        assert(store->put("/registry/pods/default/peer-" + std::to_string(n), doc.to_string(), true).ok());
    }
    void stopped(int n) {
        assert(retiring(n));
        auto options = R"({"gracePeriodSeconds":0,"preconditions":{"uid":")" + uid(n) + R"("}})";
        assert(call(HttpMethod::Delete, pods + std::to_string(n) + "?nodeName=board", options).status_code == 200);
        assert(absent(n));
    }
};

void admission() {
    Cluster c;
    for (auto bad : {R"({"replicas":1.5})", R"({"ordinals":{"start":-1}})", R"({"replicas":2,"ordinals":{"start":2147483647}})",
                     R"({"serviceName":"BAD"})", R"({"serviceName":null})", R"({"minReadySeconds":-1})",
                     R"({"podManagementPolicy":"Together"})", R"({"updateStrategy":{"type":"Recreate"}})",
                     R"({"updateStrategy":{"type":"OnDelete","rollingUpdate":{}}})",
                     R"({"updateStrategy":{"rollingUpdate":{"partition":-1}}})",
                     R"({"updateStrategy":{"rollingUpdate":{"maxUnavailable":0}}})",
                     R"({"updateStrategy":{"rollingUpdate":{"maxUnavailable":"101%"}}})",
                     R"({"revisionHistoryLimit":-1})", R"({"volumeClaimTemplates":[{}]})",
                     R"({"persistentVolumeClaimRetentionPolicy":{"whenDeleted":"Delete"}})",
                     R"({"selector":{"matchLabels":{"app":"other"}}})",
                     R"({"selector":{"matchExpressions":[{"key":"apps.kubernetes.io/pod-index","operator":"Exists"}]}})"})
        assert(c.create(bad) == 422);
    assert(c.create("{}", "?dryRun=All") == 201);
    c.at();
    assert(c.absent(0) && c.call(HttpMethod::Get, set).status_code == 404);
    assert(c.create() == 201);
    auto doc = c.get(set);
    assert(!doc.get("status") && doc.get("metadata")->get_int("generation") == 1);
    assert(doc.get("metadata")->get_string("uid") != "stale");
    const auto& spec = *doc.get("spec");
    assert(spec.get_int("replicas") == 1 && spec.get_int("revisionHistoryLimit") == 10);
    assert(spec.get_string("podManagementPolicy") == "OrderedReady");
    assert(spec.get("updateStrategy")->get_string("type") == "RollingUpdate");
    assert(c.patch(R"({"serviceName":"other"})") == 422);
    assert(c.patch(R"({"podManagementPolicy":"Parallel"})") == 422);
    assert(c.patch(R"({"selector":{"matchLabels":{"new":"yes"}},"template":{"metadata":{"labels":{"new":"yes"}}}})") == 422);
    assert(c.patch(R"({"template":{"spec":{"restartPolicy":"Never"}}})") == 422);
    assert(c.patch(R"({"template":{"metadata":{"deletionGracePeriodSeconds":0}}})") == 422);
    assert(c.call(HttpMethod::Patch, set + "/status", R"({"status":{"readyReplicas":1}})").status_code == 405);
    assert(c.call(HttpMethod::Patch, set + "/scale?dryRun=All", R"({"spec":{"replicas":9}})").status_code == 200);
    assert(c.get(set + "/scale").get("spec")->get_int("replicas") == 1);
    assert(c.patch(R"({"ordinals":{"start":2147483647}})") == 200);
    assert(c.call(HttpMethod::Patch, set + "/scale", R"({"spec":{"replicas":2}})").status_code == 422);
    c.at();
    assert(c.uid(INT32_MAX).size());
}

void ordered() {
    Cluster c;
    assert(c.create(R"({"replicas":3,"ordinals":{"start":5},"minReadySeconds":1,"revisionHistoryLimit":0,
                        "updateStrategy":{"rollingUpdate":{"partition":1}}})") == 201);
    c.at();
    const auto original = c.status().get_string("currentRevision");
    auto pod = c.pod(5);
    const auto& labels = *pod.get("metadata")->get("labels");
    assert(labels.get_string(models::kRevisionLabel) == original && labels.get_string(models::kPodIndex) == "5");
    assert(labels.get_string(models::kStatefulPodName) == "peer-5");
    assert(pod.get("spec")->get_string("hostname") == "peer-5" && pod.get("spec")->get_string("subdomain") == "peers");
    assert(!runtime::static_migration_blockers(pod.to_string()).empty());
    assert(c.absent(6) && c.absent(7));
    c.report(5);
    c.at(100);
    c.at(1099);
    assert(c.absent(6) && c.status().get_int("readyReplicas") == 1 && !c.status().get_int("availableReplicas"));
    c.at(1100);
    c.report(6);
    c.at(1101);
    assert(c.absent(7));
    c.at(2101);
    c.report(7);
    c.at(2102);
    c.at(3102);
    assert(c.status().get_int("availableReplicas") == 3);
    auto stable = c.store->current_version();
    c.at(3103);
    assert(c.store->current_version() == stable);

    assert(c.patch(v2) == 200);
    c.at(3200);
    assert(c.retiring(7) && !c.retiring(6));
    const auto old = c.uid(7);
    c.at(4000);
    assert(c.uid(7) == old && !c.retiring(6));
    c.stopped(7);
    c.at(4100);
    assert(c.uid(7) != old && c.image(7) == "two" && !c.retiring(6));
    c.report(7);
    c.at(4200);
    c.at(5199);
    assert(!c.retiring(6));
    c.at(5200);
    assert(c.retiring(6) && !c.retiring(5));
    c.stopped(6);
    c.at(5300);
    c.report(6);
    c.at(5301);
    c.at(6301);
    assert(c.status().get_int("updatedReplicas") == 2 && c.status().get_string("currentRevision") == original);

    // The partition protects the first ordinal even across its deletion.
    assert(c.call(HttpMethod::Delete, pods + "5").status_code == 200);
    c.stopped(5);
    c.at(6400);
    assert(c.image(5) == "one");
    c.report(5);
    c.at(6500);
    c.at(7500);
    assert(c.patch(R"({"updateStrategy":{"rollingUpdate":{"partition":0}}})") == 200);
    c.at(7501);
    c.stopped(5);
    c.at(7600);
    c.report(5);
    c.at(7601);
    c.at(8601);
    assert(c.status().get_int("currentReplicas") == 3 && c.status().get_string("currentRevision") != original);
    c.at(8700);
    assert(c.get("/apis/apps/v1/namespaces/default/controllerrevisions").get("items")->items().size() == 1);

    assert(c.patch(R"({"replicas":1})") == 200);
    c.at(8800);
    assert(c.retiring(7) && !c.retiring(6));
    c.stopped(7);
    c.at(8900);
    c.stopped(6);
    c.at(9000);
    assert(!c.retiring(5) && c.status().get_int("replicas") == 1);
}
void parallel_and_on_delete() {
    Cluster c;
    assert(c.create(R"({"replicas":2147483647,"podManagementPolicy":"Parallel",
                        "updateStrategy":{"rollingUpdate":{"maxUnavailable":"50%"}}})") == 201);
    c.at();
    assert(!c.absent(3) && c.absent(4));
    assert(c.patch(R"({"replicas":4})") == 200);
    for (int i = 0; i < 4; ++i) c.report(i);
    c.at();
    assert(c.patch(v2) == 200);
    c.at();
    assert(c.retiring(3) && c.retiring(2) && !c.retiring(1) && !c.retiring(0));
    c.stopped(3);
    c.at();
    assert(c.image(3) == "two" && !c.retiring(1));
    c.report(3);
    c.at();
    assert(c.retiring(1) && !c.retiring(0));
    assert(c.patch(R"({"updateStrategy":{"type":"OnDelete","rollingUpdate":null}})") == 200);
    c.stopped(2);
    c.stopped(1);
    c.at();
    c.report(1);
    c.report(2);
    c.at();
    assert(c.status().get_int("updatedReplicas") == 3 && !c.retiring(0) && c.image(0) == "one");
    const auto original = c.uid(0);
    assert(c.call(HttpMethod::Delete, pods + "0").status_code == 200);
    c.stopped(0);
    c.at();
    assert(c.uid(0) != original && c.image(0) == "two");
    c.report(0);
    c.at();
    assert(c.status().get_string("currentRevision") == c.status().get_string("updateRevision"));
}

void retry_and_rollback() {
    Cluster c;
    assert(c.create() == 201);
    c.at();
    c.report(0, "Failed", false);
    c.at(1000);
    c.at(5999);
    assert(!c.absent(0));
    c.at(6000);
    assert(c.absent(0));
    c.at(6001);
    c.report(0, "Failed", false);
    c.at(6002);
    c.at(16001);
    assert(!c.absent(0));
    c.at(16002);
    assert(c.absent(0));
    c.at(16003);
    c.report(0);
    c.at(16004);
    assert(c.patch(v2) == 200);
    c.at(16005);
    c.stopped(0);
    c.at(16006);
    c.report(0, "Running", false);
    c.at(16007);
    assert(!c.retiring(0));
    assert(c.patch(R"({"template":{"spec":{"containers":[{"name":"peer","image":"one"}]}}})") == 200);
    c.at(16008);
    c.stopped(0);
    c.at(16009);
    assert(c.image(0) == "one");
}

void retained_claims() {
    Cluster c;
    const auto with_claim = R"({"volumeClaimTemplates":[{"metadata":{"name":"log","labels":{"keep":"yes"}},
        "spec":{"resources":{"requests":{"storage":"8Ki"}},"accessModes":["ReadWriteOncePod"]}}],
        "template":{"metadata":{"labels":{"app":"peer"}},"spec":{"containers":[{"name":"writer","image":"one",
        "volumeMounts":[{"name":"log","mountPath":"/data"}]}]}}})";
    const auto path = claims + "/log-peer-0";
    assert(c.call(HttpMethod::Post, claims, R"({"metadata":{"name":"log-peer-0"},
        "spec":{"resources":{"requests":{"storage":"8Ki"}},"accessModes":["ReadWriteOncePod"]}})").status_code == 201);
    auto uid = c.get(path).get("metadata")->get_string("uid");
    assert(c.create(with_claim) == 201);
    c.at();
    assert(c.absent(0) && c.get(path).get("metadata")->get_string("uid") == uid);
    assert(c.call(HttpMethod::Delete, path).status_code == 200);
    c.at();
    const auto claim = c.get(path);
    const auto& meta = *claim.get("metadata");
    assert(!meta.get("ownerReferences") && meta.get_string("uid") != uid);
    assert(meta.get("labels")->get_string("app") == "peer" && meta.get("labels")->get_string("keep") == "yes");
    assert(models::volume_annotation(claim, models::kClaimOwner) == "peer/log");
    assert(models::volume_annotation(c.pod(0), models::kClaimUid) == meta.get_string("uid"));
    assert(c.patch(R"({"volumeClaimTemplates":[]})") == 422);
    assert(c.patch(R"({"replicas":0})") == 200);
    c.at();
    assert(c.absent(0));
    assert(c.call(HttpMethod::Delete, set).status_code == 200);
    c.at();
    assert(c.create(with_claim) == 201);
    c.at();
    assert(c.get(path).get("metadata")->get_string("uid") == meta.get_string("uid"));
    assert(models::volume_annotation(c.pod(0), models::kClaimUid) == meta.get_string("uid"));
}

void removed_node() {
    Cluster c;
    assert(c.create() == 201);
    c.at();
    c.report(0);
    const auto uid = c.uid(0);
    for (auto patch : {R"({"spec":{"nodeName":"other"}})", R"({"metadata":{"ownerReferences":[]}})",
                       R"({"metadata":{"labels":{"apps.kubernetes.io/pod-index":"1"}}})",
                       R"({"spec":{"subdomain":"elsewhere"}})"})
        assert(c.call(HttpMethod::Patch, pods + "0", patch).status_code == 422);
    assert(c.call(HttpMethod::Patch, pods + "0", R"({"metadata":{"labels":{"extra":"ok"}}})").status_code == 200);
    assert(c.store->put("/registry/nodes/other", R"({"metadata":{"name":"other"},"spec":{},
        "status":{"conditions":[{"type":"Ready","status":"True"}],"allocatable":{"memory":"1Mi"}}})", false).ok());
    auto scheduler = scheduler::create_scheduler(*c.store);
    scheduler->reconcile_cluster();
    c.at();
    assert(!models::pod_ready_condition(c.pod(0)));
    assert(c.uid(0) == uid && c.pod(0).get("spec")->get_string("nodeName") == "board");
    assert(c.status().get_int("readyReplicas") == 0);
    assert(!scheduler->schedule_pod("peer-0", "default").scheduled);
    assert(c.uid(0) == uid && !c.retiring(0));
}

void protect_disconnected_ordinal() {
    Cluster c;
    assert(c.store->put("/registry/nodes/board", R"({"metadata":{"name":"board"},"spec":{},
        "status":{"conditions":[{"type":"Ready","status":"True"}]}})", false).ok());
    assert(c.store->put("/registry/leases/kube-node-lease/board", R"({"metadata":{"name":"board"},
        "spec":{"holderIdentity":"board","leaseDurationSeconds":10,"renewTime":"2026-10-26T14:00:00.000000Z"}})", false).ok());
    assert(c.create(R"({"replicas":2})") == 201);
    c.at();
    c.report(0);
    c.at();
    c.report(1);
    c.at();
    const auto uid = c.uid(0);
    assert(c.call(HttpMethod::Post, budgets, R"({"metadata":{"name":"min"},
        "spec":{"maxUnavailable":"50%","selector":{"matchLabels":{"app":"peer"}}}})").status_code == 201);
    c.at();
    const auto budget = c.get(budgets + "/min");
    assert(budget.get("status")->get_int("expectedPods") == 2 && budget.get("status")->get_int("disruptionsAllowed") == 1);
    assert(c.call(HttpMethod::Post, pods + "0/eviction", R"({"deleteOptions":{"gracePeriodSeconds":0}})").status_code == 201);
    assert(c.retiring(0) && c.uid(0) == uid);
    assert(c.call(HttpMethod::Post, pods + "1/eviction", "{}").status_code == 429);

    // Both a live and a terminating ordinal must keep their binding
    // beyond the full toleration. A stale acknowledgement cannot free it.
    controller::NodeLifecycleController lifecycle(*c.store);
    lifecycle.reconcile_nodes(1000);
    lifecycle.reconcile_nodes(65000);
    lifecycle.reconcile_nodes(500000);
    c.at(500000);
    assert(c.retiring(0) && c.uid(0) == uid && c.pod(0).get("spec")->get_string("nodeName") == "board");
    assert(c.pod(1).get("spec")->get_string("nodeName") == "board" && !c.retiring(1));
    assert(c.status().get_int("readyReplicas") == 0);
    assert(c.call(HttpMethod::Delete, pods + "0?nodeName=board",
                  R"({"gracePeriodSeconds":0,"preconditions":{"uid":"stale"}})").status_code == 409);
    c.stopped(0);
    c.at(500001);
    assert(c.uid(0) != uid);
}
} // namespace

int main() {
    admission();
    ordered();
    parallel_and_on_delete();
    retry_and_rollback();
    retained_claims();
    removed_node();
    protect_disconnected_ordinal();
    std::cout << "[PASS] apps/v1 StatefulSet admission, ordinals, storage and rollouts\n";
}
