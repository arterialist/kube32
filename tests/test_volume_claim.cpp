// Board-local volume binding, concurrent consumers and journal recovery.
#include "api/route_handler.hpp"
#include "controller/local_volume.hpp"
#include "mem/monotonic_arena.hpp"
#include "scheduler/scheduler.hpp"
#include "storage/flash_log.hpp"

#include <cassert>
#include <iostream>
#include <thread>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string ns = "/api/v1/namespaces/default/";
const std::string claims = ns + "persistentvolumeclaims";
const std::string pods = ns + "pods";

JsonValue parse(const std::string& raw) {
    JsonValue doc;
    std::string err;
    assert(models::parse_json(raw, doc, err));
    return doc;
}

struct Flash : storage::RamFlashRegion {
    Flash() : RamFlashRegion(64 * 4096) {}
    bool failing{false};
    bool sync() override { return !failing && RamFlashRegion::sync(); }
};

std::unique_ptr<storage::Store> open_store(Flash* flash) {
    storage::StoreOptions options;
    options.enable_flash_persistence = flash != nullptr;
    options.flash_region = flash;
    auto store = storage::create_radix_store(options);
    assert(store->recover().ok());
    return store;
}

std::string volume(const std::string& name, const std::string& mode = "ReadWriteOnce",
                   const std::string& size = "64Ki", const std::string& cls = "kube32-local") {
    return R"({"metadata":{"name":")" + name + R"(","uid":"forged","annotations":{"volume.kubernetes.io/selected-node":"fake"}},
        "status":{"phase":"Bound"},"spec":{"accessModes":[")" + mode + R"("],"storageClassName":")" + cls +
        R"(","resources":{"requests":{"storage":")" + size + R"("}}}})";
}

std::string writer(const std::string& name, const std::string& claim, const std::string& extra = "") {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"volumes":[{"name":"data","persistentVolumeClaim":{"claimName":")" +
        claim + R"("}}],"containers":[{"name":"app","image":"wasm://inline/app","volumeMounts":[{"name":"data","mountPath":"/data"}]}])" +
        extra + "}}";
}

struct Cluster {
    std::unique_ptr<storage::Store> store;
    std::unique_ptr<scheduler::Scheduler> scheduler;
    api::RouteHandler handler;

    explicit Cluster(Flash* flash = nullptr)
        : store(open_store(flash)), scheduler(scheduler::create_scheduler(*store)), handler(*store, scheduler.get()) {}

    void node(const std::string& name, const std::string& medium = "flash", const std::string& free = "96Ki") {
        const auto raw = R"({"metadata":{"name":")" + name + R"(","labels":{"kubernetes.io/hostname":")" + name +
            R"("},"annotations":{"kube32.io/storage-capacity":"96Ki","kube32.io/storage-medium":")" + medium +
            R"(","kube32.io/storage-free":")" + free + R"("}},"status":{"conditions":[{"type":"Ready","status":"True"}],
            "allocatable":{"memory":"2Mi","pods":"32"}}})";
        assert(store->put("/registry/nodes/" + name, raw, true).ok());
    }
    api::HttpResponse call(HttpMethod method, const std::string& uri, const std::string& body = "") {
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(uri, req.path, req.query_string);
        req.body = body;
        req.content_type = "application/json";
        mem::MonotonicArena arena;
        return handler.handle_request(req, arena);
    }
    JsonValue get(const std::string& uri) {
        auto r = call(HttpMethod::Get, uri);
        assert(r.status_code == 200);
        return parse(r.body);
    }
    std::string create(const std::string& name, const std::string& mode = "ReadWriteOnce", const std::string& cls = "kube32-local") {
        auto r = call(HttpMethod::Post, claims, volume(name, mode, "64Ki", cls));
        assert(r.status_code == 201);
        const auto doc = parse(r.body);
        assert(doc.get("status")->get_string("phase") == "Pending");
        assert(models::volume_annotation(doc, models::kSelectedNode).empty());
        auto uid = doc.get("metadata")->get_string("uid");
        assert(uid.size() == 36 && uid != "forged");
        return uid;
    }
    void consumer(const std::string& name, const std::string& claim, const std::string& extra = "") {
        auto r = call(HttpMethod::Post, pods, writer(name, claim, extra));
        assert(r.status_code == 201);
        assert(parse(r.body).get("spec")->get_string("nodeName").empty());
    }
    std::string board(const std::string& name) {
        return get(pods + "/" + name).get("spec")->get_string("nodeName");
    }
};

void test_admission() {
    Cluster c;
    const auto path = claims + "/samples";
    for (const auto& invalid : {volume("bad", "ReadWriteMany"), volume("bad", "ReadWriteOnce", "0"),
                                volume("bad", "ReadWriteOnce", "1Gi", "shared"), volume("bad", "ReadWriteOnce", "-1"),
                                volume("../other"), volume("bad", "ReadOnlyMany"), volume("bad", "ReadWriteOnce", "3Ki", "")})
        assert(c.call(HttpMethod::Post, claims, invalid).status_code == 422);
    assert(c.call(HttpMethod::Post, "/api/v1/namespaces/bad_ns/persistentvolumeclaims", volume("samples")).status_code == 422);
    auto custom_finalizer = volume("samples");
    custom_finalizer.insert(custom_finalizer.find("\"name\":"), R"("finalizers":["unqualified"],)");
    assert(c.call(HttpMethod::Post, claims, custom_finalizer).status_code == 422);
    assert(c.call(HttpMethod::Post, claims + "?dryRun=All", volume("samples")).status_code == 201);
    assert(c.call(HttpMethod::Get, path).status_code == 404);
    c.create("samples");
    assert(c.call(HttpMethod::Patch, path, R"({"spec":{"resources":{"requests":{"storage":"2Ki"}}}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, path + "/status", R"({"status":{"phase":"Bound"}})").status_code == 405);
    assert(c.call(HttpMethod::Delete, path, R"({"preconditions":{"uid":"other"}})").status_code == 409);
    assert(c.call(HttpMethod::Patch, path, R"({"status":{"phase":"Bound"},"metadata":{"finalizers":null}})").status_code == 200);
    const auto doc = c.get(path + "/status");
    assert(doc.get("status")->get_string("phase") == "Pending");
    assert(doc.get("metadata")->get("finalizers")->items().size() == 1);
    c.node("a");
    assert(c.call(HttpMethod::Post, pods, writer("bad", "samples", R"(,"nodeName":"a")")).status_code == 422);
    auto test = writer("dry", "samples");
    const auto preview = c.scheduler->pick_node(test, "");
    assert(preview.scheduled && preview.target_node == "a");
    assert(c.call(HttpMethod::Post, pods + "?dryRun=All", test).status_code == 201);
    assert(c.get(path).get("status")->get_string("phase") == "Pending");
    assert(c.get("/api/v1/persistentvolumeclaims").get("items")->items().size() == 1);
    assert(c.call(HttpMethod::Delete, path).status_code == 200);
}

void test_constraints() {
    Cluster c;
    c.node("a", "flash");
    c.node("b", "sd", "16Ki");
    auto uid = c.create("log", "ReadWriteOnce", "kube32-sd");
    c.consumer("writer", "log");
    assert(!c.scheduler->schedule_pod("writer", "default").scheduled);
    assert(c.get(claims + "/log").get("status")->get_string("phase") == "Pending");
    c.node("b", "sd");
    assert(c.scheduler->schedule_pod("writer", "default").scheduled && c.board("writer") == "b");
    assert(models::volume_annotation(c.get(pods + "/writer"), models::kClaimUid) == uid);
    assert(models::volume_annotation(c.get(pods + "/writer"), models::kClaimCapacity) == "65536");
    assert(models::volume_annotation(c.get(pods + "/writer"), models::kClaimAccess) == "ReadWriteOnce");
    assert(c.call(HttpMethod::Patch, pods + "/writer", R"({"metadata":{"annotations":{"kube32.io/volume-capacity":"1000000"}}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, pods + "/writer", R"({"metadata":{"annotations":{"kube32.io/volume-uid":null}}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, pods + "/writer", R"({"spec":{"nodeName":"a"}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, claims + "/log", R"({"metadata":{"annotations":{"volume.kubernetes.io/selected-node":"a"}}})").status_code == 200);
    assert(models::volume_annotation(c.get(claims + "/log"), models::kSelectedNode) == "b");

    c.consumer("peer", "log");
    c.create("more", "ReadWriteOnce", "kube32-sd");
    c.consumer("other", "more");
    c.scheduler->reconcile_cluster();
    assert(c.board("peer") == "b" && c.board("other").empty());
    assert(c.get(pods + "/other").to_string().find("Insufficient local storage") != std::string::npos);
    assert(c.store->remove("/registry/nodes/b").ok());
    c.scheduler->reconcile_cluster();
    assert(c.board("writer").empty() && c.board("peer").empty());
    c.node("b", "flash");
    assert(!c.scheduler->schedule_pod("writer", "default").scheduled);
    c.node("b", "sd", "0");
    assert(c.scheduler->schedule_pod("writer", "default").scheduled && c.board("writer") == "b");
}

void test_card_constraint() {
    for (const auto& extra : {R"("securityContext":{"capabilities":{"add":["SD_CARD"]}},)",
                              R"("resources":{"requests":{"hardware.kube32.io/sd":"1"}},)"}) {
        Cluster c;
        c.node("a");
        c.create("log");
        auto manifest = writer("sensor", "log");
        manifest.insert(manifest.find("\"volumeMounts\""), extra);
        assert(c.call(HttpMethod::Post, pods, manifest).status_code == 201);
        assert(!c.scheduler->schedule_pod("sensor", "default").scheduled);
        c.node("b", "sd");
        assert(c.scheduler->schedule_pod("sensor", "default").scheduled);
        assert(c.board("sensor") == "b");
    }
}

void test_exclusive_and_deletion() {
    Cluster c;
    c.node("a");
    c.node("b");
    auto uid = c.create("exclusive", "ReadWriteOncePod");
    const auto path = claims + "/exclusive";
    std::vector<std::thread> clients;
    for (int i = 0; i < 8; ++i) c.consumer("pod-" + std::to_string(i), "exclusive");
    for (int i = 0; i < 8; ++i) clients.emplace_back([&, i] {
        c.scheduler->schedule_pod("pod-" + std::to_string(i), "default");
    });
    for (auto& t : clients) t.join();
    std::string active;
    for (int i = 0; i < 8; ++i) {
        const auto pod = "pod-" + std::to_string(i);
        if (c.board(pod).empty()) continue;
        assert(active.empty());
        active = pod;
    }
    assert(!active.empty());
    assert(c.call(HttpMethod::Delete, path + "?dryRun=All").status_code == 202);
    assert(!models::claim_deleting(c.get(path)));
    assert(c.call(HttpMethod::Delete, path).status_code == 202);
    assert(models::claim_deleting(c.get(path)));
    assert(c.call(HttpMethod::Post, claims, volume("exclusive")).status_code == 409);
    c.scheduler->reconcile_cluster();
    assert(c.get(path).get("metadata")->get_string("uid") == uid);
    assert(c.call(HttpMethod::Delete, pods + "/" + active, R"({"gracePeriodSeconds":0})").status_code == 200);
    c.scheduler->reconcile_cluster();
    assert(c.call(HttpMethod::Get, path).status_code == 404);
    assert(c.create("exclusive", "ReadWriteOncePod") != uid);
    assert(c.call(HttpMethod::Delete, path, R"({"preconditions":{"uid":")" + uid + R"("}})").status_code == 409);
}

void test_independent_finalizers() {
    Cluster c;
    c.node("a");
    const auto path = claims + "/log";
    const auto hold = R"({"metadata":{"finalizers":["lab.example/archive"]}})";
    const auto release = R"({"metadata":{"finalizers":[]}})";
    for (bool archive_first : {true, false}) {
        c.create("log", "ReadWriteOncePod");
        assert(c.call(HttpMethod::Patch, path, hold).status_code == 200);
        c.consumer("writer", "log");
        assert(c.scheduler->schedule_pod("writer", "default").scheduled);
        assert(c.board("writer") == "a");
        assert(c.call(HttpMethod::Delete, path).status_code == 202);
        assert(c.get(path).get("metadata")->get("finalizers")->items().size() == 2);
        if (archive_first) {
            assert(c.call(HttpMethod::Patch, path, release).status_code == 200);
            auto meta = *c.get(path).get("metadata");
            assert(meta.get("finalizers")->items().at(0).string() == "kubernetes.io/pvc-protection");
            assert(c.call(HttpMethod::Patch, path, hold).status_code == 422);
        }
        assert(c.call(HttpMethod::Delete, pods + "/writer?gracePeriodSeconds=0").status_code == 200);
        c.scheduler->reconcile_cluster();
        if (!archive_first) {
            auto meta = *c.get(path).get("metadata");
            assert(meta.get("finalizers")->items().size() == 1);
            assert(meta.get("finalizers")->items().at(0).string() == "lab.example/archive");
            assert(c.call(HttpMethod::Patch, path, release).status_code == 200);
        }
        assert(c.call(HttpMethod::Get, path).status_code == 404);
    }
}

void test_claim_before_consumer() {
    Flash flash;
    std::string uid;
    {
        Cluster c(&flash);
        c.node("a");
        uid = c.create("journal");
        c.consumer("writer", "journal");
        flash.failing = true;
        assert(!c.scheduler->schedule_pod("writer", "default").scheduled);
        assert(c.board("writer").empty());
        // A retry may see the assigned claim in memory. It still must
        // synchronize the original journal write before releasing the Pod.
        assert(!c.scheduler->schedule_pod("writer", "default").scheduled);
        assert(c.board("writer").empty());
        flash.failing = false;
        assert(c.scheduler->schedule_pod("writer", "default").scheduled);
        assert(c.board("writer") == "a");
        // No shutdown flush. The claim must already be durable.
    }
    Cluster recovered(&flash);
    const auto claim = recovered.get(claims + "/journal");
    assert(claim.get("metadata")->get_string("uid") == uid);
    assert(claim.get("spec")->get_string("volumeName") == "pvc-" + uid);
    assert(models::volume_annotation(claim, models::kSelectedNode) == "a");
    // Node records, including their last Ready condition, also survive a
    // restart. Explicitly take a out of service before introducing b.
    assert(recovered.store->remove("/registry/nodes/a").ok());
    recovered.node("b");
    recovered.consumer("another", "journal");
    assert(!recovered.scheduler->schedule_pod("another", "default").scheduled);
    recovered.node("a");
    assert(recovered.scheduler->schedule_pod("another", "default").scheduled);
    assert(recovered.board("another") == "a");
}
} // namespace

int main() {
    test_admission();
    test_constraints();
    test_card_constraint();
    test_exclusive_and_deletion();
    test_independent_finalizers();
    test_claim_before_consumer();
    std::cout << "Local volume claims passed\n";
}
