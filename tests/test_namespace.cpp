// Namespace admission and cleanup, including controller writes, races and
// interrupted sweeps on the same flash format the control board uses.
#include "api/route_handler.hpp"
#include "controller/namespace_controller.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "storage/flash_log.hpp"

#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string namespaces = "/api/v1/namespaces";
const std::string lab = namespaces + "/lab";
const std::string config = lab + "/configmaps";
const std::string base = "/registry/configmaps/lab/";
const std::string one = R"({"metadata":{"name":"one"}})";
const std::string create = R"({"metadata":{"name":"lab"}})";

JsonValue parse(const std::string& raw) {
    JsonValue doc;
    std::string error;
    assert(models::parse_json(raw, doc, error));
    return doc;
}

auto open_store(storage::FlashRegion* region = nullptr) {
    storage::StoreOptions options;
    options.enable_flash_persistence = region != nullptr;
    options.flash_region = region;
    auto store = storage::create_radix_store(options);
    if (region) assert(store->recover().ok());
    return store;
}

struct Cluster {
    std::unique_ptr<storage::Store> store;
    api::RouteHandler api;

    explicit Cluster(storage::FlashRegion* region = nullptr) : store(open_store(region)), api(*store) {}

    api::HttpResponse call(HttpMethod method, const std::string& path, const std::string& body = "") {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        req.body = body;
        req.content_type = method == HttpMethod::Patch ? "application/merge-patch+json" : "application/json";
        api::normalize_uri(path, req.path, req.query_string);
        return api.handle_request(req, arena);
    }

    JsonValue ok(HttpMethod method, const std::string& path, const std::string& body = "") {
        auto reply = call(method, path, body);
        if (reply.status_code >= 300) std::cerr << path << " -> " << reply.body << "\n";
        assert(reply.status_code >= 200 && reply.status_code < 300);
        return parse(reply.body);
    }

    bool present(const std::string& key) {
        std::string json;
        return store->get(key, json).ok();
    }

    size_t count(const std::string& prefix) {
        std::vector<std::string> items;
        assert(store->list(prefix, items).ok());
        return items.size();
    }

    void drain() {
        for (int i = 0; i < 40; ++i)
            if (!controller::reconcile_namespaces(*store)) return;
        assert(false && "namespace did not finish deletion");
    }
};

void lifecycle() {
    Cluster c;
    for (const char* name : {"default", "kube-system", "kube-public", "kube-node-lease", "kube32-cluster"}) {
        const std::string path = namespaces + "/" + name;
        assert(c.call(HttpMethod::Delete, path).status_code == 403);
        assert(c.ok(HttpMethod::Get, path).get("status")->get_string("phase") == "Active");
    }
    assert(c.call(HttpMethod::Post, config, one).status_code == 404);
    assert(c.call(HttpMethod::Post, config + "?dryRun=All", one).status_code == 404);
    assert(c.call(HttpMethod::Post, namespaces, R"({"metadata":{"name":"lab"},"spec":{"finalizers":["bad"]}})").status_code == 422);
    auto created = c.ok(HttpMethod::Post, namespaces,
        R"({"metadata":{"name":"lab","uid":"forged","deletionTimestamp":"old","deletionGracePeriodSeconds":0},)"
        R"("status":{"phase":"Terminating"}})");
    const auto uid = created.get("metadata")->get_string("uid");
    assert(!uid.empty() && uid != "forged" && !created.get("metadata")->get("deletionTimestamp"));
    assert(created.get("status")->get_string("phase") == "Active");
    assert(created.get("spec")->get("finalizers")->arr_val.at(0).str_val == "kubernetes");
    c.ok(HttpMethod::Post, config, one);
    assert(c.call(HttpMethod::Delete, lab, R"({"preconditions":{"uid":"stale"}})").status_code == 409);
    const auto before = c.store->current_version();
    auto preview = c.ok(HttpMethod::Delete, lab + "?dryRun=All");
    assert(preview.get("status")->get_string("phase") == "Terminating");
    assert(c.store->current_version() == before);
    assert(!controller::reconcile_namespaces(*c.store) && c.present(base + "one"));
    auto start = c.call(HttpMethod::Delete, lab);
    assert(start.status_code == 202);
    const auto rev = c.store->current_version();
    assert(c.call(HttpMethod::Delete, lab).status_code == 202 && c.store->current_version() == rev);
    assert(c.call(HttpMethod::Post, namespaces, create).status_code == 409);
    assert(c.call(HttpMethod::Post, config, one).status_code == 403);
    assert(c.call(HttpMethod::Post, config + "?dryRun=All", one).status_code == 403);
    assert(c.call(HttpMethod::Post, lab + "/pods", one).status_code == 403);
    assert(c.store->put("/registry/jobs/lab/late", one, true).code == storage::StatusCode::Forbidden);
    auto patched = c.ok(HttpMethod::Patch, lab,
        R"({"metadata":{"deletionTimestamp":null,"deletionGracePeriodSeconds":null},"status":{"phase":"Active"},"spec":{"finalizers":[]}})");
    assert(patched.get("status")->get_string("phase") == "Terminating" && patched.get("metadata")->get("deletionTimestamp"));
    assert(patched.get("spec")->get("finalizers")->arr_val.size() == 1);
    c.drain();
    assert(!c.present(base + "one") && c.call(HttpMethod::Get, lab).status_code == 404);
    assert(c.store->put("/registry/jobs/lab/late", one, false).code == storage::StatusCode::NotFound);
    const auto replacement = c.ok(HttpMethod::Post, namespaces, create);
    assert(replacement.get("metadata")->get_string("uid") != uid);
    c.ok(HttpMethod::Post, config, one);
    assert(c.call(HttpMethod::Delete, lab, R"({"preconditions":{"uid":")" + uid + R"("}})").status_code == 409);
    assert(!controller::reconcile_namespaces(*c.store) && c.present(base + "one"));
}

void namespaced_writes() {
    storage::RamFlashRegion region(64 * 4096);
    const std::string leases = "/apis/coordination.k8s.io/v1/namespaces/lab/leases";
    const std::string lease = leases + "/one";
    const std::string events = lab + "/events";
    const std::string projected = "/apis/events.k8s.io/v1/namespaces/lab/events";
    const std::string wrong = R"({"metadata":{"name":"one","namespace":"default"}})";
    const std::string body = R"({"spec":{"holderIdentity":"board-a","leaseDurationSeconds":15}})";
    const std::string event = R"({"involvedObject":{"kind":"Pod","name":"app","uid":"old"},"message":"ready","reason":"Started"})";
    {
        Cluster c(&region);
        assert(c.call(HttpMethod::Put, lease, body).status_code == 404);
        assert(c.call(HttpMethod::Post, events, event).status_code == 404);
        c.ok(HttpMethod::Post, namespaces, create);
        for (const auto& endpoint : {config, leases, lab + "/secrets", lab + "/services"}) {
            assert(c.call(HttpMethod::Post, endpoint, wrong).status_code == 422);
            assert(c.call(HttpMethod::Post, endpoint, R"({"metadata":{"name":"a/b"}})").status_code == 422);
        }
        assert(c.call(HttpMethod::Post, events, R"({"involvedObject":{"name":"a","namespace":"other"}})").status_code == 400);
        assert(c.call(HttpMethod::Post, events, R"({"involvedObject":{"name":"a/b"}})").status_code == 400);
        assert(c.call(HttpMethod::Post, projected, R"({"metadata":{"namespace":"other"},"regarding":{"name":"a"}})").status_code == 400);
        assert(c.call(HttpMethod::Put, lease, wrong).status_code == 422);
        auto first = c.ok(HttpMethod::Put, lease, body);
        auto uid = first.get("metadata")->get_string("uid");
        auto version = first.get("metadata")->get_string("resourceVersion");
        assert(!uid.empty() && !version.empty() && first.get("metadata")->get_string("name") == "one");
        assert(c.call(HttpMethod::Post, leases, one).status_code == 409);
        auto renew = c.ok(HttpMethod::Put, lease, body);
        assert(renew.get("metadata")->get_string("uid") == uid);
        assert(renew.get("metadata")->get_string("resourceVersion") != version);
        assert(c.call(HttpMethod::Put, lease, first.to_string()).status_code == 409);
        assert(c.call(HttpMethod::Delete, lease, R"({"preconditions":{"uid":"other"}})").status_code == 409);
        assert(c.call(HttpMethod::Patch, lease, wrong).status_code == 422);
        assert(c.call(HttpMethod::Patch, lease, R"({"metadata":{"uid":"forged"}})").status_code == 409);
        c.ok(HttpMethod::Post, config, one);
        assert(c.call(HttpMethod::Patch, config + "/one", wrong).status_code == 422);
        auto updated = c.ok(HttpMethod::Put, config + "/one", R"({"metadata":{"deletionGracePeriodSeconds":0}})");
        assert(!updated.get("metadata")->get("deletionGracePeriodSeconds"));
        assert(updated.get("metadata")->get_string("name") == "one");
        assert(updated.get("metadata")->get_string("namespace") == "lab");
        auto posted = c.ok(HttpMethod::Post, events, event);
        auto name = posted.get("metadata")->get_string("name");
        assert(posted.get("metadata")->get_string("namespace") == "lab");
        assert(!posted.get("metadata")->get_string("resourceVersion").empty());
        assert(c.ok(HttpMethod::Post, events, event).get_int("count") == 2);
        assert(c.call(HttpMethod::Put, events + "/" + name, posted.to_string()).status_code == 409);
        auto next = event;
        next.replace(next.find("old"), 3, "new");
        assert(c.ok(HttpMethod::Post, events, next).get_int("count") == 1);
        assert(c.count("/registry/events/lab/") == 2);
        const auto view = projected + "/" + name;
        auto patched = c.ok(HttpMethod::Patch, view, R"({"note":"joined"})");
        assert(patched.get_string("reason") == "Started" && patched.get_string("note") == "joined");
        assert(patched.get("regarding")->get_string("uid") == "old");
        assert(c.call(HttpMethod::Patch, view, R"({"metadata":{"namespace":"other"}})").status_code == 422);
        assert(c.call(HttpMethod::Delete, view, R"({"preconditions":{"uid":"other"}})").status_code == 409);
        assert(c.store->commit().ok());
    }
    {
        Cluster c(&region);
        assert(c.present(base + "one"));
        assert(!c.count("/registry/events/lab/") && !c.count("/registry/leases/lab/"));
        c.ok(HttpMethod::Delete, lab);
        assert(c.call(HttpMethod::Put, lease, body).status_code == 403);
        assert(c.call(HttpMethod::Post, events, event).status_code == 403);
        c.drain();
    }
}

void scope_and_order() {
    Cluster c;
    c.ok(HttpMethod::Post, namespaces, create);
    c.ok(HttpMethod::Post, namespaces, R"({"metadata":{"name":"lab-east"}})");
    for (const char* resource : {"deployments", "cronjobs", "jobs", "devices", "daemonsets", "checkpoints", "services",
                                 "networkpolicies", "poddisruptionbudgets", "ingresses", "configmaps", "leases", "events", "secrets"}) {
        std::string root = "/registry/" + std::string(resource) + "/";
        assert(c.store->put(root + "lab/one", one, false).ok());
        assert(c.store->put(root + "lab-east/one", one, false).ok());
    }
    const std::string claim = "/registry/persistentvolumeclaims/lab/notes";
    const std::string pod = "/registry/pods/lab/live";
    assert(c.store->put(claim, R"({"metadata":{"name":"notes","finalizers":["kubernetes.io/pvc-protection"]}})", false).ok());
    assert(c.store->put(pod, R"({"metadata":{"name":"live","namespace":"lab","uid":"task-1"},)"
                             R"("spec":{"nodeName":"worker","terminationGracePeriodSeconds":9},"status":{"phase":"Running"}})", false).ok());
    std::vector<std::string> deletions;
    auto w = c.store->watch("/registry/", [&](const storage::WatchEvent& ev) {
        if (ev.type == storage::WatchEventType::Deleted) deletions.push_back(ev.key);
    });
    c.ok(HttpMethod::Delete, lab);
    assert(controller::reconcile_namespaces(*c.store));
    assert(!c.present("/registry/deployments/lab/one") && c.present(pod));
    assert(controller::reconcile_namespaces(*c.store));
    auto stopping = c.ok(HttpMethod::Get, lab + "/pods/live");
    assert(stopping.get("metadata")->get_int("deletionGracePeriodSeconds") == 9);
    assert(controller::reconcile_namespaces(*c.store));
    assert(c.present(claim) && c.present("/registry/networkpolicies/lab/one") && c.present("/registry/secrets/lab/one"));
    assert(c.ok(HttpMethod::Get, lab).get("status")->get("conditions")->arr_val.at(0).get_string("type") == "NamespaceContentRemaining");
    c.ok(HttpMethod::Delete, lab + "/pods/live", R"({"gracePeriodSeconds":0,"preconditions":{"uid":"task-1"}})");
    c.drain();
    c.store->unwatch(w);
    assert(!c.present(claim) && !c.present(pod) && !c.present("/registry/namespaces/lab"));
    assert(deletions.size() == 17 && deletions.back() == "/registry/namespaces/lab");
    int neighbors = 0;
    assert(c.store->visit("/registry/", [&](const std::string& k, const std::string&) {
        if (k.find("/lab-east/") != std::string::npos) ++neighbors;
        assert(k.find("/lab/") == std::string::npos);
        return true;
    }).ok());
    assert(neighbors == 14);
}

void finalizers() {
    Cluster c;
    const auto ns = c.ok(HttpMethod::Post, namespaces,
        R"({"metadata":{"name":"lab"},"spec":{"finalizers":["lab.example.com/archive"]}})");
    assert(ns.get("spec")->get("finalizers")->arr_val.size() == 2);
    c.ok(HttpMethod::Post, config, R"({"metadata":{"name":"one","finalizers":["lab.example.com/record"]}})");
    c.ok(HttpMethod::Delete, lab);
    assert(c.call(HttpMethod::Patch, lab + "/finalize", "{}").status_code == 405);
    assert(c.call(HttpMethod::Put, lab + "/finalize",
        R"({"metadata":{"name":"lab"},"spec":{"finalizers":["lab.example.com/extra"]}})").status_code == 422);
    for (int i = 0; i < 3; ++i) assert(controller::reconcile_namespaces(*c.store));
    assert(c.ok(HttpMethod::Get, config + "/one").get("metadata")->get("deletionTimestamp"));
    auto current = c.ok(HttpMethod::Get, lab);
    assert(current.get("status")->get("conditions")->arr_val.at(0).get_string("type") == "NamespaceFinalizersRemaining");
    const auto blocked = c.store->current_version();
    assert(controller::reconcile_namespaces(*c.store) && c.store->current_version() == blocked);
    c.ok(HttpMethod::Patch, config + "/one", R"({"metadata":{"finalizers":[]}})");
    for (int i = 0; i < 2; ++i) assert(controller::reconcile_namespaces(*c.store));
    assert(!c.present(base + "one"));
    current = c.ok(HttpMethod::Get, lab);
    const auto& remaining = current.get("spec")->get("finalizers")->arr_val;
    assert(remaining.size() == 1 && remaining.at(0).str_val == "lab.example.com/archive");
    current.get_mut("spec")->get_mut("finalizers")->arr_val.clear();
    c.ok(HttpMethod::Put, lab + "/finalize", current.to_string());
    c.drain();
    assert(!c.present("/registry/namespaces/lab"));
}

void recovery() {
    storage::RamFlashRegion region(64 * 4096);
    {
        auto old = open_store(&region);
        for (int i = 0; i < 25; ++i) {
            const auto name = "map-" + std::to_string(i);
            assert(old->put(base + name, R"({"metadata":{"name":")" + name + R"(","uid":"legacy"}})", false).ok());
        }
        assert(old->commit().ok());
    }
    std::string uid;
    {
        Cluster c(&region);
        auto ns = c.ok(HttpMethod::Get, lab);
        uid = ns.get("metadata")->get_string("uid");
        assert(!uid.empty() && c.count(base) == 25);
        assert(c.ok(HttpMethod::Get, config + "/map-0").get("metadata")->get_string("uid") == "legacy");
        assert(c.call(HttpMethod::Delete, lab).status_code == 202);
        assert(controller::reconcile_namespaces(*c.store));
        assert(c.count(base) == 17 && c.present("/registry/namespaces/lab"));
    }
    {
        Cluster c(&region);
        auto ns = c.ok(HttpMethod::Get, lab);
        assert(ns.get("metadata")->get_string("uid") == uid && controller::terminating_namespace(ns));
        assert(c.count(base) == 17 && c.call(HttpMethod::Post, config, one).status_code == 403);
        controller::WorkloadController workloads(*c.store);
        for (int i = 0; i < 6; ++i) workloads.reconcile();
        assert(!c.present("/registry/namespaces/lab"));
    }
    {
        Cluster c(&region);
        assert(!c.present("/registry/namespaces/lab") && !c.count(base));
        assert(c.ok(HttpMethod::Post, namespaces, create).get("metadata")->get_string("uid") != uid);
    }
}

void concurrent_creates() {
    Cluster c;
    c.ok(HttpMethod::Post, namespaces, create);
    std::atomic<bool> start{false};
    std::vector<std::thread> writers;
    for (int i = 0; i < 4; ++i) {
        writers.emplace_back([&, i] {
            while (!start.load()) std::this_thread::yield();
            for (int j = 0; j < 32; ++j) {
                const auto name = "race-" + std::to_string(i * 32 + j);
                const auto body = R"({"metadata":{"name":")" + name + R"("}})";
                if (i % 2) {
                    auto result = c.store->put(base + name, body, false);
                    assert(result.ok() || result.code == storage::StatusCode::Forbidden || result.code == storage::StatusCode::NotFound);
                } else {
                    const auto code = c.call(HttpMethod::Post, config, body).status_code;
                    assert(code == 201 || code == 403 || code == 404);
                }
            }
        });
    }
    start = true;
    c.ok(HttpMethod::Delete, lab);
    c.drain();
    for (auto& w : writers) w.join();
    assert(!c.count(base));
    assert(!c.present("/registry/namespaces/lab"));
}
} // namespace

int main() {
    lifecycle();
    namespaced_writes();
    scope_and_order();
    finalizers();
    recovery();
    concurrent_creates();
    std::cout << "Namespace lifecycle, finalizers, recovery and concurrent admission passed\n";
}
