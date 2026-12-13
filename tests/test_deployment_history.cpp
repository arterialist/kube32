// Deployment revisions survive controller restarts and keep the referenced
// module alive. A denied revision cannot displace the running build.
#include "api_test_cluster.hpp"
#include "api/inline_images.hpp"
#include "controller/deployment_controller.hpp"
#include "models/deployment.hpp"

#include <map>

using namespace kube32;
using namespace kube32::test;

namespace {
const std::string apps = "/apis/apps/v1/namespaces/default/";
const std::string deployments = apps + "deployments";
const std::string rollout = deployments + "/sampler";
const std::string sets = apps + "replicasets";
const std::string pods = "/api/v1/namespaces/default/pods";
const std::string quotas = "/api/v1/namespaces/default/resourcequotas";
const std::string manifest = R"({"metadata":{"name":"sampler","annotations":{"deployment.kubernetes.io/revision":"88",
    "kubectl.kubernetes.io/last-applied-configuration":"excluded","kubernetes.io/change-cause":"first"}},
    "spec":{"selector":{"matchLabels":{"app":"sampler"}},"replicas":0,"template":{"metadata":{"labels":{"app":"sampler"}},
    "spec":{"containers":[{"name":"sample","image":"embedded/echo:v1"}]}}}})";

std::string revision(const JsonValue& doc) {
    auto a = doc.get("metadata")->get("annotations");
    return a ? a->get_string(models::kDeploymentRevision) : "";
}

std::map<int, JsonValue> history(Cluster& c) {
    auto list = c.ok(HttpMethod::Get, sets + "?labelSelector=app%3Dsampler");
    assert(list.get_string("kind") == "ReplicaSetList");
    std::map<int, JsonValue> result;
    for (auto& rs : list.get_mut("items")->mutable_items()) {
        int id = std::stoi(revision(rs));
        assert(result.emplace(id, std::move(rs)).second);
    }
    return result;
}

void update(Cluster& c, int n) {
    c.ok(HttpMethod::Patch, rollout,
         R"({"spec":{"template":{"spec":{"containers":[{"image":"embedded/echo:v)" + std::to_string(n) +
         R"(","name":"sample"}]}}}})");
}

void lifecycle() {
    Cluster c;
    controller::DeploymentController dc(*c.store);
    assert(revision(c.ok(HttpMethod::Post, deployments, manifest)).empty());
    for (const char* bad : {R"({"revisionHistoryLimit":-1})", R"({"revisionHistoryLimit":1.1})",
                            R"({"revisionHistoryLimit":"5"})", R"({"revisionHistoryLimit":2147483648})",
                            R"({"selector":null})", R"({"selector":{"matchLabels":{"app":"different"}}})",
                            R"({"template":{"metadata":{"labels":{"app":"other"}}}})"}) {
        assert(c.call(HttpMethod::Patch, rollout, std::string("{\"spec\":") + bad + "}").status_code == 422);
    }
    dc.reconcile();
    auto dep = c.ok(HttpMethod::Get, rollout);
    assert(revision(dep) == "1");
    auto items = history(c);
    assert(items.size() == 1);
    const auto& rs = items.at(1);
    assert(models::has_owner(rs, "Deployment", dep.get("metadata")->get_string("uid")));
    const auto& meta = *rs.get("metadata");
    assert(!meta.get("annotations")->get("kubectl.kubernetes.io/last-applied-configuration"));
    const auto h = meta.get("labels")->get_string("pod-template-hash");
    const auto& spec = *rs.get("spec");
    assert(!h.empty() && spec.get("selector")->get("matchLabels")->get_string("pod-template-hash") == h);
    assert(spec.get("template")->get("metadata")->get("labels")->get_string("pod-template-hash") == h);
    const auto path = sets + "/" + meta.get_string("name");
    assert(c.ok(HttpMethod::Get, path + "/status").get("status")->get_int("replicas", -1) == 0);
    assert(c.ok(HttpMethod::Get, path + "/scale").get("spec")->get_int("replicas", -1) == 0);
    assert(c.call(HttpMethod::Post, sets, rs.to_string()).status_code == 405);
    for (auto verb : {HttpMethod::Delete, HttpMethod::Put, HttpMethod::Patch}) {
        assert(c.call(verb, path, "{}").status_code == 405);
        assert(c.call(verb, path + "/status", "{}").status_code == 405);
        assert(c.call(verb, path + "/scale", R"({"spec":{"replicas":3}})").status_code == 405);
    }
    assert(revision(c.ok(HttpMethod::Patch, rollout,
        R"({"metadata":{"annotations":{"deployment.kubernetes.io/revision":"900","kubernetes.io/change-cause":"annotated"}}})")) == "1");
    dc.reconcile();
    assert(history(c).at(1).get("metadata")->get("annotations")->get_string("kubernetes.io/change-cause") == "annotated");
    c.ok(HttpMethod::Patch, rollout, R"({"spec":{"minReadySeconds":5}})");
    dc.reconcile();
    auto adjusted = history(c);
    assert(adjusted.size() == 1 && adjusted.at(1).get("spec")->get_int("minReadySeconds") == 5);
    assert(adjusted.at(1).get("metadata")->get_int("generation") == 2);
    assert(adjusted.at(1).get("status")->get_int("observedGeneration") == 2);
    auto stable = c.store->current_version();
    dc.reconcile();
    assert(c.store->current_version() == stable);

    c.ok(HttpMethod::Patch, rollout, R"({"spec":{"paused":true,"revisionHistoryLimit":1}})");
    update(c, 2);
    dc.reconcile();
    assert(history(c).size() == 1);
    update(c, 3);
    c.ok(HttpMethod::Patch, rollout, R"({"spec":{"paused":false}})");
    dc.reconcile();
    items = history(c);
    assert(items.size() == 2 && items.at(2).to_string().find("echo:v3") != std::string::npos);
    update(c, 4);
    dc.reconcile();
    items = history(c);
    assert(items.size() == 2 && items.count(2) && items.count(3));
    assert(c.call(HttpMethod::Get, path).status_code == 404);

    // A same-name create before the orphan collector runs must not
    // adopt an old set that was generated from the same template.
    const auto old_uid = items.at(3).get("metadata")->get_string("uid");
    c.ok(HttpMethod::Delete, rollout);
    auto fresh = c.ok(HttpMethod::Post, deployments, manifest);
    update(c, 4);
    dc.reconcile();
    items = history(c);
    assert(items.size() == 1 && items.at(1).get("metadata")->get_string("uid") != old_uid);
    assert(models::has_owner(items.at(1), "Deployment", fresh.get("metadata")->get_string("uid")));
    c.ok(HttpMethod::Delete, rollout);
    dc.reconcile();
    assert(c.count(models::kReplicaSets) == 0);
}

void controller_link() {
    Cluster c;
    controller::DeploymentController dc(*c.store);
    auto pod = c.ok(HttpMethod::Post, pods, R"({"metadata":{"name":"observer","ownerReferences":[
        {"apiVersion":"apps/v1","kind":"Deployment","name":"sampler","uid":"other"}]},
        "spec":{"containers":[{"name":"app","image":"embedded/echo"}]}})");
    assert(!models::deployment_owner(*pod.get("metadata")));
    dc.reconcile();
    assert(c.count("/registry/pods/") == 1);
    // Old controller-created Pods still need orphan cleanup.
    c.ok(HttpMethod::Patch, pods + "/observer", R"({"metadata":{"ownerReferences":[
        {"apiVersion":"apps/v1","kind":"Deployment","name":"sampler","uid":"other","controller":true}]}})");
    dc.reconcile();
    assert(c.count("/registry/pods/") == 0);
}

void quota_and_availability() {
    Cluster c;
    controller::DeploymentController dc(*c.store);
    c.ok(HttpMethod::Post, quotas, R"({"metadata":{"name":"sets"},"spec":{"hard":{"count/replicasets.apps":"1"}}})");
    c.ok(HttpMethod::Post, deployments, manifest);
    c.ok(HttpMethod::Patch, rollout, R"({"spec":{"replicas":1,"strategy":{"type":"Recreate"},"revisionHistoryLimit":0}})");
    dc.reconcile();
    auto first = c.ok(HttpMethod::Get, pods).get("items")->items().at(0);
    auto original = first.get("metadata")->get_string("uid");
    const std::string ready = R"({"status":{"phase":"Running","conditions":[{"type":"Ready","status":"True"}]}})";
    c.ok(HttpMethod::Patch, pods + "/" + first.get("metadata")->get_string("name") + "/status", ready);
    dc.reconcile();
    assert(history(c).at(1).get("status")->get_int("readyReplicas") == 1);
    update(c, 2);
    dc.reconcile();
    auto failed = c.ok(HttpMethod::Get, rollout);
    assert(failed.get("status")->to_string().find("FailedCreate") != std::string::npos);
    assert(revision(failed) == "1" && history(c).size() == 1);
    assert(c.ok(HttpMethod::Get, pods).get("items")->items().at(0).get("metadata")->get_string("uid") == original);
    c.ok(HttpMethod::Delete, quotas + "/sets");
    dc.reconcile();
    assert(history(c).size() == 2); // Wait for availability even with a zero limit.
    auto second = c.ok(HttpMethod::Get, pods).get("items")->items().at(0);
    assert(second.get("metadata")->get_string("uid") != original);
    c.ok(HttpMethod::Patch, pods + "/" + second.get("metadata")->get_string("name") + "/status", ready);
    dc.reconcile();
    auto final = history(c);
    assert(final.size() == 1 && final.count(2));
}

void image_retention() {
    storage::RamFlashRegion flash(128 * 4096);
    const std::string images = "/apis/kube32.io/v1/images/";
    std::string digest;
    {
        Cluster c(&flash);
        c.api.inline_images().set_grace_ms(0);
        controller::DeploymentController dc(*c.store);
        auto inline_dep = c.ok(HttpMethod::Post, deployments,
            R"({"metadata":{"name":"sampler"},"spec":{"replicas":0,"template":{"metadata":{"labels":{"app":"sampler"},)"
            R"("annotations":{"kube32.io/wasm-base64":"AGFzbQEAAAA="}},"spec":{"containers":[{"name":"c","image":"inline/s"}]}}}})");
        digest = inline_dep.get("spec")->get("template")->get("metadata")->get("annotations")->get_string("kube32.io/wasm-sha256");
        assert(digest.size() == 64);
        dc.reconcile();
        c.ok(HttpMethod::Patch, rollout, R"({"spec":{"template":{"metadata":{"annotations":null},
             "spec":{"containers":[{"name":"c","image":"embedded/echo"}]}}}})");
        dc.reconcile();
        assert(history(c).size() == 2 && !c.count("/registry/pods/"));
        assert(c.api.inline_images().collect_garbage() == 0);
        assert(c.store->commit().ok());
    }
    Cluster c(&flash);
    c.api.inline_images().set_grace_ms(0);
    controller::DeploymentController dc(*c.store);
    dc.reconcile();
    assert(history(c).size() == 2);
    c.api.inline_images().collect_garbage();
    assert(c.call(HttpMethod::Get, images + digest).body == std::string("\0asm\1\0\0\0", 8));
    c.ok(HttpMethod::Patch, rollout, R"({"spec":{"revisionHistoryLimit":0}})");
    dc.reconcile();
    c.api.inline_images().collect_garbage();
    assert(history(c).size() == 1 && !c.count("/images/") && !c.count("/blobs/"));
}

} // namespace

int main() {
    lifecycle();
    controller_link();
    quota_and_availability();
    image_retention();
    std::cout << "Deployment history, rollback ownership, availability and retention passed\n";
}
