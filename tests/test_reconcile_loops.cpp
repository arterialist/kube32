// When the controllers run a pass (controller/reconcile_trigger.hpp): after a
// change to what they read, at a time they asked for, at the resync, and not
// otherwise. First the trigger on its own, with times given; then the
// Deployment, Device and DaemonSet controllers on their threads: no pass
// while nothing changes (Node heartbeats, Leases and Events included), a
// scaled Deployment gets its pods within one reconcile interval, a deleted
// pod comes back, a resync repairs what a missed change left, and a failed
// driver pod is replaced when its wait ends, with nothing else changing.

#include "api/route_handler.hpp"
#include "api/timestamp_backfill.hpp"
#include "app/service_client.hpp"
#include "controller/deployment_controller.hpp"
#include "controller/device_controller.hpp"
#include "controller/reconcile_trigger.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"
#include "osal/thread.hpp"
#include "storage/store.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace kube32;

namespace {

std::unique_ptr<storage::Store> ram_store() {
    storage::StoreOptions o;
    o.enable_flash_persistence = false;
    return storage::create_radix_store(o);
}

api::HttpResponse call(api::RouteHandler& h, api::HttpMethod m, const std::string& path, const std::string& body = "",
                       const std::string& content_type = "application/json") {
    mem::MonotonicArena arena;
    api::HttpRequest req;
    req.method = m;
    req.path = path;
    req.body = body;
    req.content_type = content_type;
    return h.handle_request(req, arena);
}

models::JsonValue parse(const std::string& json) {
    models::JsonValue doc;
    std::string err;
    bool ok = models::parse_json(json, doc, err);
    assert(ok);
    return doc;
}

// Waits up to `ms` for `cond`; true when it held
bool eventually(const std::function<bool()>& cond, uint32_t ms = 2000) {
    const uint64_t end = osal::System::get_uptime_ms() + ms;
    while (osal::System::get_uptime_ms() < end) {
        if (cond()) return true;
        osal::Thread::sleep_ms(5);
    }
    return cond();
}

// The store as the controllers see it, with a switch that keeps them from
// hearing of changes: a change they missed
class MutedStore : public storage::Store {
public:
    explicit MutedStore(storage::Store& real) : real_(real) {}
    void set_write_check(WriteCheck check) override { real_.set_write_check(check); }
    std::atomic<bool> muted{false};
    bool refuse_pods{false};
    std::function<void()> after_pods;
    std::function<void()> after_snapshot;
    std::function<void()> before_cas;
    std::atomic<unsigned> scans{0};

    storage::Status visit(const std::string& prefix, storage::Visitor visit) override {
        auto status = real_.visit(prefix, visit);
        if (prefix == "/registry/pods/default/") {
            ++scans;
            if (auto hook = std::exchange(after_pods, {})) hook();
        }
        return status;
    }

    storage::Status get(const std::string& k, std::string& o) override { return real_.get(k, o); }
    storage::Status put(const std::string& k, const std::string& j, bool ow) override {
        if (refuse_pods && k.rfind("/registry/pods/", 0) == 0) return storage::Status::StorageFull();
        return real_.put(k, j, ow);
    }
    storage::Status remove(const std::string& k, uint64_t version = 0) override {
        if (version && before_cas) before_cas();
        return real_.remove(k, version);
    }
    storage::Status list(const std::string& p, std::vector<std::string>& o) override { return real_.list(p, o); }
    storage::Status persist() override { return real_.persist(); }
    storage::Status recover() override { return real_.recover(); }
    storage::Status get_extended(const std::string& k, std::string& o, uint64_t* v) override { return real_.get_extended(k, o, v); }
    storage::Status put_extended(const std::string& k, const std::string& j, bool ow, bool p, uint64_t e, uint64_t* v) override {
        if (refuse_pods && k.rfind("/registry/pods/", 0) == 0) return storage::Status::StorageFull();
        if (e && before_cas) before_cas();
        return real_.put_extended(k, j, ow, p, e, v);
    }
    storage::Status list_extended(const std::string& p, std::vector<std::string>& o, std::vector<std::string>* k) override {
        return real_.list_extended(p, o, k);
    }
    uint32_t watch(const std::string& prefix, storage::WatchCallback cb) override {
        return real_.watch(prefix, [this, cb](const storage::WatchEvent& ev) {
            if (!muted.load()) cb(ev);
        });
    }
    void unwatch(uint32_t id) override { real_.unwatch(id); }
    storage::Status visit_versioned(const std::string& prefix, storage::VersionedVisitor fn) override {
        return real_.visit_versioned(prefix, fn);
    }
    storage::Status visit_snapshot(const std::string& prefix, storage::SnapshotVisitor fn, uint64_t& version) override {
        auto status = real_.visit_snapshot(prefix, fn, version);
        if (auto hook = std::exchange(after_snapshot, {})) hook();
        return status;
    }
    uint32_t observe_revisions(const std::string& prefix, storage::RevisionCallback cb, uint64_t& version) override {
        return real_.observe_revisions(prefix, std::move(cb), version);
    }
    uint64_t current_version() const override { return real_.current_version(); }

private:
    storage::Store& real_;
};

void test_time_sync_races() {
    auto real = ram_store();
    MutedStore writer(*real);
    uint64_t wall = 0, up = 1000;
    auto backfill = std::make_unique<api::TimestampBackfill>(writer, 64, [&] { return wall; }, [&] { return up; });
    const auto key = "/registry/cronjobs/default/sampler";
    const auto before = R"({"metadata":{"name":"sampler"},"spec":{"suspend":false}})";
    const auto after = R"({"metadata":{"name":"sampler"},"spec":{"suspend":true}})";
    assert(real->put(key, before, false).ok());
    wall = 1793620800000ULL;
    up += 60000;
    writer.before_cas = [&] { assert(real->put(key, after, true).ok()); };
    assert(backfill->run() == 0 && backfill->pending() == 1);
    std::string stored;
    assert(real->get(key, stored).ok() && parse(stored).get("spec")->get_bool("suspend"));
    writer.before_cas = {};
    assert(backfill->run() == 1);
    assert(real->get(key, stored).ok() && parse(stored).get("spec")->get_bool("suspend"));
    assert(parse(stored).get("metadata")->get_string("creationTimestamp") == "2026-11-02T11:59:00Z");
    assert(real->remove(key).ok());
    assert(real->put(key, before, false).ok());
    writer.before_cas = [&] { assert(real->remove(key).ok()); };
    assert(backfill->run() == 0 && !real->get(key, stored).ok());
    assert(backfill->pending() == 0);

    assert(real->put(key, before, false).ok());
    writer.before_cas = [&] {
        ++up;
        assert(real->remove(key).ok());
        assert(real->put(key, after, false).ok());
    };
    assert(backfill->run() == 0 && backfill->pending() == 1);
    writer.before_cas = {};
    for (size_t i = 0; i < 34; ++i)
        assert(real->put("/registry/configmaps/default/item-" + std::to_string(i), before, false).ok());
    assert(backfill->run() == 35 && backfill->pending() == 0);
    assert(real->get(key, stored).ok() && parse(stored).get("spec")->get_bool("suspend"));
    assert(parse(stored).get("metadata")->get_string("creationTimestamp") == "2026-11-02T12:00:00Z");

    // The store has collected both listeners when the first one removes
    // the second. No notification may reach the destroyed backfill.
    backfill.reset();
    auto watch = real->watch(key, [&](const storage::WatchEvent&) { backfill.reset(); });
    backfill = std::make_unique<api::TimestampBackfill>(*real);
    assert(real->remove(key).ok() && !backfill);
    real->unwatch(watch);
}

// The writer runs after the scan releases its lock but before the route
// serializes its response. A watch at the returned revision must see it.
void test_list_revision_race() {
    auto real = ram_store();
    MutedStore store(*real);
    api::RouteHandler client(store);
    for (const auto& [path, prefix] : std::vector<std::pair<std::string, std::string>>{
            {"/api/v1/pods", "/registry/pods/default/"},
            {"/api/v1/namespaces/default/configmaps", "/registry/configmaps/default/"},
            {"/apis/apps/v1/namespaces/default/deployments", "/registry/deployments/default/"},
            {"/apis/batch/v1/namespaces/default/cronjobs", "/registry/cronjobs/default/"}}) {
        for (bool empty : {true, false}) {
            const auto revision = real->current_version();
            store.after_snapshot = [&, key = prefix + "added"] {
                if (empty) assert(real->put(key, R"({"metadata":{"name":"added"}})", false).ok());
                else assert(real->remove(key).ok());
            };
            auto result = call(client, api::HttpMethod::Get, path);
            assert(!store.after_snapshot && real->current_version() == revision + 1);
            auto list = parse(result.body);
            assert(list.get("metadata")->get_string("resourceVersion") == std::to_string(revision));
            assert(list.get("items")->arr_val.empty() == empty);
        }
    }
}

// Force a real controller write after the API has read the Deployment but
// before it can commit a patch. No sleeps or thread scheduling assumptions.
void test_controller_write_races() {
    using api::HttpMethod;
    auto real = ram_store();
    MutedStore api_store(*real);
    api::RouteHandler client(api_store);
    api::RouteHandler other(*real);
    const std::string path = "/apis/apps/v1/namespaces/default/deployments";
    const std::string item = path + "/web";
    const std::string manifest = R"({"metadata":{"name":"web"},"spec":{"replicas":1,
        "template":{"spec":{"containers":[{"name":"app","image":"wasm://v1"}]}}}})";
    auto create = call(client, HttpMethod::Post, path, manifest);
    assert(create.status_code == 201);
    const auto uid = parse(create.body).get("metadata")->get_string("uid");
    auto get = [&] { return parse(call(client, HttpMethod::Get, item).body); };
    auto patch = [&](const std::string& p, const std::string& body) {
        return call(client, HttpMethod::Patch, p, body, "application/merge-patch+json");
    };
    int conflicts = 3;
    api_store.before_cas = [&] {
        if (conflicts > 0) {
            --conflicts;
            assert(call(other, HttpMethod::Patch, item + "/status",
                        R"({"status":{"replicas":)" + std::to_string(3 - conflicts) + "}}").status_code == 200);
        }
    };
    auto applied = patch(item, R"({"spec":{"replicas":4}})");
    assert(applied.status_code == 200 && conflicts == 0);
    auto doc = get();
    assert(doc.get("spec")->get_int("replicas") == 4 && doc.get("status")->get_int("replicas") == 3);
    assert(doc.get("metadata")->get_int("generation") == 2);
    conflicts = 2;
    auto scale = patch(item + "/scale", R"({"spec":{"replicas":5}})");
    assert(scale.status_code == 200 && conflicts == 0);
    assert(parse(scale.body).get("metadata")->get_string("uid") == uid);
    assert(get().get("metadata")->get_int("generation") == 3);
    for (auto p : {item, item + "/scale", item + "/status"}) {
        const auto rv = get().get("metadata")->get_string("resourceVersion");
        conflicts = 1;
        assert(patch(p, R"({"metadata":{"resourceVersion":")" + rv + R"("},"spec":{"replicas":6}})").status_code == 409);
        assert(conflicts == 0);
        assert(patch(p, R"({"metadata":{"uid":"stale"},"spec":{"replicas":6}})").status_code == 409);
        assert(get().get("spec")->get_int("replicas") == 5);
    }
    // Re-evaluate an RFC 6902 test against the latest object.
    bool first = true;
    api_store.before_cas = [&] {
        if (std::exchange(first, false))
            assert(call(other, HttpMethod::Patch, item + "/scale", R"({"spec":{"replicas":2}})").status_code == 200);
    };
    assert(call(client, HttpMethod::Patch, item, R"([{"op":"test","path":"/spec/replicas","value":5},
        {"op":"replace","path":"/spec/replicas","value":7}])", "application/json-patch+json").status_code == 422);
    assert(get().get("spec")->get_int("replicas") == 2);
    // No implicit or explicit retries across deletion and name reuse.
    for (auto method : {HttpMethod::Patch, HttpMethod::Delete}) {
        first = true;
        api_store.before_cas = [&] {
            if (std::exchange(first, false)) {
                assert(call(other, HttpMethod::Delete, item).status_code == 200);
                assert(call(other, HttpMethod::Post, path, manifest).status_code == 201);
            }
        };
        assert(call(client, method, item, method == HttpMethod::Delete ? "{}" : R"({"spec":{"replicas":9}})").status_code == 409);
        assert(get().get("spec")->get_int("replicas") == 1);
    }
    assert(call(client, HttpMethod::Delete, item, R"({"preconditions":{"uid":")" + uid + R"("}})").status_code == 409);
    api_store.before_cas = {};
    assert(call(client, HttpMethod::Delete, item + "/status").status_code == 405);
    assert(call(client, HttpMethod::Delete, item + "/scale").status_code == 405);

    const std::string maps = "/api/v1/namespaces/default/configmaps";
    assert(call(client, HttpMethod::Post, maps, R"({"metadata":{"name":"settings"}})").status_code == 201);
    first = true;
    api_store.before_cas = [&] {
        if (std::exchange(first, false))
            assert(call(other, HttpMethod::Patch, maps + "/settings", R"({"data":{"board":"s3"}})").status_code == 200);
    };
    auto settings = patch(maps + "/settings", R"({"data":{"rate":"2"}})");
    assert(settings.status_code == 200);
    auto data = *parse(settings.body).get("data");
    assert(data.get_string("board") == "s3" && data.get_string("rate") == "2");
    assert(patch(maps + "/settings", R"({"metadata":{"resourceVersion":"1"}})").status_code == 409);
    first = true;
    assert(call(client, HttpMethod::Delete, maps + "/settings").status_code == 200 && !first);
}

std::string node_json(const std::string& name, const std::string& labels, const std::string& message, const std::string& report = "") {
    const std::string ann = report.empty() ? "" : R"(,"annotations":{"kube32.io/i2c-devices":)" +
                                                  models::JsonValue{models::JsonType::String, false, 0, report, {}, {}}.to_string() + "}";
    return R"({"kind":"Node","metadata":{"name":")" + name + R"(","labels":{"kubernetes.io/hostname":")" + name + "\"" + labels + "}" + ann +
           R"(},"status":{"conditions":[{"type":"Ready","status":"True","message":")" + message +
           R"("}],"allocatable":{"memory":"300Ki"},"daemonEndpoints":{"kubeletEndpoint":{"Port":7000}}}})";
}

// A request reads a Pod before its readiness changes, then finishes after
// another request populated the cache. The old lookup must not overwrite it.
void test_service_cache_revision() {
    auto real = ram_store();
    MutedStore store(*real);
    auto resolver = app::make_store_service_resolver(store);
    app::ServiceTarget target;
    const std::string service = "/registry/services/default/web";
    const std::string key = "/registry/pods/default/echo";
    const std::string node = "/registry/nodes/board";
    auto lookup = [&](app::ServiceTarget& result, bool fresh = false) {
        return resolver->resolve("default", "web", 80, result, fresh);
    };
    assert(!lookup(target) && target.no_service);
    assert(store.put(service, R"({"metadata":{"name":"web"},"spec":{"selector":{"app":"web"},"ports":[{"port":80,"targetPort":8080}]}})", true).ok());
    auto pod = [&](const char* ready) {
        const std::string json = R"({"metadata":{"name":"echo","labels":{"app":"web"}},"spec":{"nodeName":"board"},)"
            R"("status":{"phase":"Running","podIP":"10.0.0.2","conditions":[{"type":"Ready","status":")" + std::string(ready) + R"("}]}})";
        assert(store.put(key, json, true).ok());
    };
    pod("True");
    assert(store.put(node, node_json("board", "", "up"), true).ok());
    assert(lookup(target) && target.endpoints.at(0).port == 7000);
    assert(store.put(node, node_json("board", "", "heartbeat"), true).ok());
    assert(lookup(target) && store.scans == 1);
    std::string changed = node_json("board", "", "new listener");
    changed.replace(changed.find("7000"), 4, "17000");
    assert(store.put(node, changed, true).ok());
    assert(lookup(target) && target.endpoints.at(0).port == 17000 && target.endpoints.at(0).target_port == 8080);
    assert(store.scans == 2);

    store.after_pods = [&] {
        pod("False");
        app::ServiceTarget updated;
        assert(!lookup(updated) && !updated.no_service && updated.endpoints.empty());
    };
    assert(!lookup(target, true) && target.endpoints.empty());
    assert(!lookup(target) && target.endpoints.empty() && store.scans == 4);
    pod("True");
    assert(lookup(target) && target.endpoints.at(0).port == 17000);
    assert(store.remove(node).ok());
    assert(lookup(target) && target.endpoints.at(0).port == 8080);
}

// The writes a quiet cluster still makes: a Node heartbeat, its Lease, an Event
void background_writes(storage::Store& store, int n) {
    store.put("/registry/nodes/node-a", node_json("node-a", "", "heartbeat " + std::to_string(n)), true);
    store.put("/registry/leases/kube-node-lease/node-a", R"({"kind":"Lease","metadata":{"name":"node-a"},"spec":{"renewTime":")" +
                                                             std::to_string(n) + R"("}})", true);
    store.put("/registry/events/default/e" + std::to_string(n), R"({"kind":"Event","metadata":{"name":"e"}})", true);
}

std::vector<models::JsonValue> pods(storage::Store& store, const std::string& prefix = "/registry/pods/") {
    std::vector<std::string> jsons;
    store.list(prefix, jsons);
    std::vector<models::JsonValue> out;
    for (const auto& j : jsons) out.push_back(parse(j));
    return out;
}

// The node's kubelet as the controllers see it: every pod bound or pinned to it runs
void run_pods(storage::Store& store) {
    std::vector<std::string> jsons, keys;
    store.list_extended("/registry/pods/", jsons, &keys);
    for (size_t i = 0; i < jsons.size(); ++i) {
        models::JsonValue p = parse(jsons[i]);
        const models::JsonValue* st = p.get("status");
        if (st && st->get_string("phase", "") == "Running") continue;
        p.set("status", parse(R"({"phase":"Running","conditions":[{"type":"Ready","status":"True"}]})"));
        store.put(keys[i], p.to_string(), true);
    }
}


// The pass count once a loop has settled: unchanged for half a second (a
// pass a change started may still be due when a test begins to count)
template <typename Loop>
static uint64_t settled_passes(Loop& loop) {
    uint64_t passes = loop.passes();
    for (int i = 0; i < 50; ++i) {
        osal::Thread::sleep_ms(500);
        const uint64_t now = loop.passes();
        if (now == passes) break;
        passes = now;
    }
    return passes;
}

void test_trigger() {
    std::cout << "[RUN] test_trigger" << std::endl;
    auto store = ram_store();
    controller::ReconcileTrigger t(*store, controller::ReconcileTriggerConfig{100, 1000});
    t.watch("/registry/deployments/");
    t.watch_fields("/registry/nodes/", [](const models::JsonValue& n) { return controller::ReconcileTrigger::hash({n.get("metadata")->get("labels")->to_string()}); });
    store->put("/registry/nodes/node-a", node_json("node-a", "", "up"), true);
    using R = controller::ReconcileTrigger;
    assert(t.due(1000) == R::kChange);   // the first pass
    assert(t.due(1050) == R::kNone);

    // A change waits for the shortest interval, then is due once
    store->put("/registry/deployments/default/web", "{}", true);
    assert(t.due(1060) == R::kNone);
    assert(t.due(1100) == R::kChange);
    assert(t.due(1250) == R::kNone);
    // Prefixes not watched, and Node writes that move no field read, are no change
    store->put("/registry/pods/default/p", "{}", true);
    background_writes(*store, 1);
    assert(t.due(1300) == R::kNone);
    // A label, a new Node and a deleted one are
    store->put("/registry/nodes/node-a", node_json("node-a", R"(,"board":"x")", "up"), true);
    assert(t.due(1400) == R::kChange);
    store->put("/registry/nodes/node-b", node_json("node-b", "", "up"), true);
    assert(t.due(1500) == R::kChange);
    store->remove("/registry/nodes/node-b");
    assert(t.due(1600) == R::kChange);
    assert(t.due(1700) == R::kNone);

    // A time asked for; a pass forgets the times asked before it
    t.wake_at(1850);
    t.wake_at(1900);
    assert(t.due(1800) == R::kNone);
    assert(t.due(1850) == R::kTimer);
    assert(t.due(1950) == R::kNone);
    // The resync, a period after the last pass
    assert(t.due(2849) == R::kNone);
    assert(t.due(2850) == R::kResync);

    // A change made while a pass runs makes the next one due
    store->put("/registry/deployments/default/web", "{\"a\":1}", true);
    assert(t.due(3000) == R::kChange);
    store->put("/registry/deployments/default/web", "{\"a\":2}", true);
    assert(t.due(3100) == R::kChange);

    // wait() sleeps until a change comes, or until interrupted
    controller::ReconcileTrigger slow(*store, controller::ReconcileTriggerConfig{100, 60000});
    slow.watch("/registry/deployments/");
    assert(slow.due(1000) == R::kChange);
    std::thread writer([&] {
        osal::Thread::sleep_ms(50);
        store->put("/registry/deployments/default/web", "{\"a\":3}", true);
    });
    const uint64_t t0 = osal::System::get_uptime_ms();
    slow.wait(2000, 10000);
    assert(osal::System::get_uptime_ms() - t0 < 2000);
    writer.join();
    assert(slow.due(2000) == R::kChange);
    slow.interrupt();
    const uint64_t t1 = osal::System::get_uptime_ms();
    slow.wait(2100, 10000);
    assert(osal::System::get_uptime_ms() - t1 < 1000);
    std::cout << "[PASS] test_trigger" << std::endl;
}

void test_ready_window_between_passes() {
    auto store = ram_store();
    api::RouteHandler h(*store);
    controller::DeploymentController dc(*store);
    const std::string key = "/registry/deployments/default/web";
    auto available = [&] {
        std::string doc;
        assert(store->get(key, doc).ok());
        return parse(doc).get("status")->get_int("availableReplicas");
    };
    assert(call(h, api::HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments",
        R"({"metadata":{"name":"web"},"spec":{"replicas":1,"minReadySeconds":2,
            "template":{"spec":{"containers":[{"name":"c","image":"wasm://v1"}]}}}})").status_code == 201);
    dc.reconcile_at(0);
    auto pod = pods(*store).at(0);
    const auto name = pod.get("metadata")->get_string("name");
    auto write = [&](const char* state) {
        pod.set("status", parse(std::string(R"({"phase":"Running","conditions":[{"type":"Ready","status":")") +
                                state + R"("}]})"));
        assert(store->put("/registry/pods/default/" + name, pod.to_string(), true).ok());
    };
    // Before NTP sync, a worker sends neither timestamps nor transition
    // IDs. A full not-ready cycle can fit inside one reconcile interval.
    write("True");
    dc.reconcile_at(100);
    write("False");
    write("True");
    dc.reconcile_at(2100);
    assert(!available());
    dc.reconcile_at(4099);
    assert(!available());
    dc.reconcile_at(4100);
    assert(available() == 1);

    // After sync, repeat status reports and metadata writes keep the timer.
    const std::string path = "/api/v1/namespaces/default/pods/" + name;
    auto report = [&](const char* state) {
        assert(call(h, api::HttpMethod::Patch, path + "/status",
            std::string(R"({"status":{"conditions":[{"type":"Ready","status":")") + state + R"("}]}})",
            "application/merge-patch+json").status_code == 200);
    };
    report("True");
    dc.reconcile_at(5000);
    report("True");
    assert(call(h, api::HttpMethod::Patch, path, R"({"metadata":{"labels":{"site":"lab"}}})",
                "application/merge-patch+json").status_code == 200);
    dc.reconcile_at(7000);
    assert(available() == 1);
    osal::Thread::sleep_ms(5);
    report("False");
    report("True");
    dc.reconcile_at(7100);
    assert(!available());
    dc.reconcile_at(9100);
    assert(available() == 1);
}

void test_rollout() {
    auto store = ram_store();
    api::RouteHandler h(*store);
    controller::DeploymentController dc(*store);
    const std::string path = "/apis/apps/v1/namespaces/default/deployments";
    const std::string web = path + "/web";
    auto patch = [&](const std::string& body) {
        return call(h, api::HttpMethod::Patch, web, body, "application/merge-patch+json");
    };
    auto state = [&]() {
        std::string json;
        assert(store->get("/registry/deployments/default/web", json).ok());
        return *parse(json).get("status");
    };
    auto count = [&](const char* field) { return state().get_int(field, 0); };
    auto reason = [&](const std::string& text) { return state().to_string().find(text) != std::string::npos; };
    auto create = call(h, api::HttpMethod::Post, path, R"({"metadata":{"name":"web"},"spec":{
        "replicas":3,"minReadySeconds":2,"progressDeadlineSeconds":5,
        "strategy":{"rollingUpdate":{"maxSurge":"25%","maxUnavailable":"25%"}},
        "template":{"metadata":{"labels":{"app":"web"}},"spec":{"containers":[{"name":"c","image":"wasm://v1"}]}}}})");
    assert(create.status_code == 201);
    const std::string old = parse(create.body).get("metadata")->get_string("resourceVersion", "");
    assert(!old.empty());
    dc.reconcile_at(100);
    assert(count("updatedReplicas") == 3 && count("readyReplicas") == 0);
    run_pods(*store);
    dc.reconcile_at(200);
    assert(count("readyReplicas") == 3 && count("availableReplicas") == 0);
    dc.reconcile_at(2200);
    assert(count("availableReplicas") == 3 && reason("NewReplicaSetAvailable"));

    // Admission is identical for writes to a Deployment and its scale.
    const uint64_t before = store->current_version();
    for (const auto& body : {R"({"spec":{"replicas":-1}})", R"({"spec":{"replicas":2.5}})",
                             R"({"spec":{"template":null}})", R"({"spec":{"template":{"spec":{"containers":[]}}}})",
                             R"({"spec":{"template":{"spec":{"containers":[{"name":"empty"}]}}}})",
                             R"({"spec":{"progressDeadlineSeconds":2}})", R"({"spec":{"paused":"true"}})",
                             R"({"spec":{"strategy":{"type":"Unknown"}}})",
                             R"({"spec":{"strategy":{"rollingUpdate":{"maxUnavailable":"110%"}}}})",
                             R"({"spec":{"strategy":{"rollingUpdate":{"maxSurge":"-1%"}}}})",
                             R"({"spec":{"strategy":{"rollingUpdate":{"maxSurge":0,"maxUnavailable":"0%"}}}})"})
        assert(patch(body).status_code == 422);
    assert(call(h, api::HttpMethod::Patch, web + "/scale", R"({"spec":{"replicas":-2}})").status_code == 422);
    assert(call(h, api::HttpMethod::Put, web, create.body).status_code == 409);
    assert(store->current_version() == before);

    // Three replicas round to a surge of one and zero unavailable. Even
    // many passes and a deadline cannot remove a serving old pod.
    assert(patch(R"({"spec":{"template":{"spec":{"containers":[{"name":"c","image":"wasm://v2"}]}}}})").status_code == 200);
    dc.reconcile_at(2300);
    assert(pods(*store).size() == 4 && count("updatedReplicas") == 1);
    for (uint64_t t = 2400; t <= 7400; t += 100) {
        dc.reconcile_at(t);
        assert(count("availableReplicas") == 3 && pods(*store).size() == 4);
    }
    assert(reason("ProgressDeadlineExceeded"));
    run_pods(*store);
    dc.reconcile_at(7500);
    assert(!reason("ProgressDeadlineExceeded"));
    assert(count("readyReplicas") == 4 && count("availableReplicas") == 3);
    dc.reconcile_at(9499);
    assert(count("updatedReplicas") == 1);
    dc.reconcile_at(9500);
    assert(count("updatedReplicas") == 2 && count("availableReplicas") == 3);
    assert(patch(R"({"spec":{"paused":true}})").status_code == 200);
    run_pods(*store);
    dc.reconcile_at(9600);
    dc.reconcile_at(20000);
    assert(reason("DeploymentPaused") && count("updatedReplicas") == 2);
    assert(patch(R"({"spec":{"paused":false}})").status_code == 200);
    dc.reconcile_at(21000);
    assert(count("updatedReplicas") == 3 && count("replicas") == 4);
    run_pods(*store);
    dc.reconcile_at(21100);
    dc.reconcile_at(23100);
    assert(count("updatedReplicas") == 3 && count("replicas") == 3 && reason("NewReplicaSetAvailable"));

    // Switching to a zero-surge strategy lets a scarce resource change
    // hands, but a second healthy pod must remain until its peer is ready.
    assert(patch(R"({"spec":{"minReadySeconds":0,"strategy":{"rollingUpdate":{"maxSurge":0,"maxUnavailable":1}},
                      "template":{"spec":{"containers":[{"name":"c","image":"wasm://v3"}]}}}})").status_code == 200);
    dc.reconcile_at(23200);
    dc.reconcile_at(23300);
    assert(count("updatedReplicas") == 1 && count("availableReplicas") == 2 && count("replicas") == 3);

    // Recreate on a bound node waits for termination before starting v4.
    for (auto& pod : pods(*store)) {
        pod.get_mut("spec")->set("nodeName", parse("\"worker\""));
        assert(store->put("/registry/pods/default/" + pod.get("metadata")->get_string("name", ""), pod.to_string(), true).ok());
    }
    assert(patch(R"({"spec":{"strategy":{"type":"Recreate","rollingUpdate":null},
                      "template":{"spec":{"containers":[{"name":"c","image":"wasm://v4"}]}}}})").status_code == 200);
    dc.reconcile_at(24000);
    dc.reconcile_at(24100);
    assert(count("terminatingReplicas") == 3 && count("replicas") == 0 && count("updatedReplicas") == 0);
    for (const auto& pod : pods(*store)) {
        assert(!pod.get("metadata")->get_string("deletionTimestamp", "").empty());
        assert(store->remove("/registry/pods/default/" + pod.get("metadata")->get_string("name", "")).ok());
    }
    dc.reconcile_at(24200);
    assert(count("updatedReplicas") == 3 && count("terminatingReplicas") == 0);
    assert(patch(R"({"spec":{"replicas":0}})").status_code == 200);
    dc.reconcile_at(24300);
    assert(pods(*store).empty() && count("replicas") == 0);
    std::cout << "[PASS] availability, admission, deadlines, pause and Recreate" << std::endl;
}

void test_rollout_backoff() {
    auto store = ram_store();
    api::RouteHandler h(*store);
    controller::DeploymentController dc(*store);
    const std::string path = "/apis/apps/v1/namespaces/default/deployments";
    assert(call(h, api::HttpMethod::Post, path, R"({"metadata":{"name":"web"},"spec":{
        "progressDeadlineSeconds":3,"template":{"spec":{"containers":[{"name":"c","image":"wasm://missing"}]}}}})").status_code == 201);
    auto only_pod = [&]() {
        auto list = pods(*store);
        assert(list.size() == 1);
        return list.front();
    };
    auto fail = [&]() {
        auto p = only_pod();
        p.set("status", parse(R"({"phase":"Failed"})"));
        assert(store->put("/registry/pods/default/" + p.get("metadata")->get_string("name", ""), p.to_string(), true).ok());
    };
    auto phase = [&]() { return only_pod().get("status")->get_string("phase", ""); };
    dc.reconcile_at(1);
    fail();
    dc.reconcile_at(100);
    const auto blocked = store->current_version();
    dc.reconcile_at(2099);
    assert(phase() == "Failed" && store->current_version() == blocked);
    dc.reconcile_at(2100);
    assert(phase() == "Pending");
    fail();
    dc.reconcile_at(2200);
    dc.reconcile_at(6199);
    assert(phase() == "Failed");
    std::string dep;
    assert(store->get("/registry/deployments/default/web", dep).ok());
    assert(dep.find("PodBackoff") != std::string::npos && dep.find("ProgressDeadlineExceeded") != std::string::npos);
    dc.reconcile_at(6200);
    assert(phase() == "Pending");
    assert(store->get("/registry/deployments/default/web", dep).ok() && dep.find("ProgressDeadlineExceeded") != std::string::npos);
    fail();
    dc.reconcile_at(6300);
    assert(call(h, api::HttpMethod::Patch, path + "/web",
                R"({"spec":{"template":{"spec":{"containers":[{"name":"c","image":"wasm://good"}]}}}})",
                "application/merge-patch+json").status_code == 200);
    dc.reconcile_at(6400);
    assert(phase() == "Pending" && only_pod().to_string().find("wasm://good") != std::string::npos);
    assert(store->get("/registry/deployments/default/web", dep).ok() && dep.find("ProgressDeadlineExceeded") == std::string::npos);
    std::cout << "[PASS] retry backoff, progress and recovery" << std::endl;
}

void test_rollout_store_refusal() {
    auto real = ram_store();
    MutedStore store(*real);
    api::RouteHandler h(store);
    controller::DeploymentControllerConfig cfg;
    cfg.max_changes_per_deployment = 2;
    controller::DeploymentController dc(store, nullptr, cfg);
    assert(call(h, api::HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments",
                R"({"metadata":{"name":"web"},"spec":{"replicas":10,"template":{"spec":{"containers":[{"name":"c","image":"wasm://v1"}]}}}})").status_code == 201);
    store.refuse_pods = true;
    dc.reconcile_at(100);
    assert(pods(store).empty());
    std::string doc;
    assert(store.get("/registry/deployments/default/web", doc).ok());
    assert(doc.find("FailedCreate") != std::string::npos && parse(doc).get("status")->get_int("replicas", -1) == 0);
    for (const auto& event : pods(store, "/registry/events/"))
        assert(event.get_string("reason", "") != "SuccessfulCreate");
    store.refuse_pods = false;
    dc.reconcile_at(1200);
    assert(pods(store).size() == 2);
    assert(store.get("/registry/deployments/default/web", doc).ok() && doc.find("FailedCreate") == std::string::npos);
    std::cout << "[PASS] bounded creates and storage refusal" << std::endl;
}

void test_deployment_loop() {
    std::cout << "[RUN] test_deployment_loop" << std::endl;
    auto real = ram_store();
    MutedStore store(*real);
    api::RouteHandler h(*real);
    controller::DeploymentControllerConfig cfg;
    cfg.reconcile_interval_ms = 50;
    cfg.resync_interval_ms = 1500;
    controller::DeploymentController dc(store, nullptr, cfg);
    assert(dc.start());
    auto owned = [&] {
        size_t n = 0;
        for (const auto& p : pods(*real)) n += p.get("metadata")->get_string("deletionTimestamp", "").empty() ? 1 : 0;
        return n;
    };

    assert(call(h, api::HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments",
                R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"web"},"spec":{"replicas":1,
                    "selector":{"matchLabels":{"app":"web"}},"template":{"metadata":{"labels":{"app":"web"}},
                    "spec":{"containers":[{"name":"c","image":"wasm://embedded/echo"}]}}}})").status_code == 201);
    assert(eventually([&] { return owned() == 1; }));
    run_pods(*real);
    assert(eventually([&] {
        std::string d;
        real->get("/registry/deployments/default/web", d);
        return parse(d).get("status")->get_int("readyReplicas", 0) == 1;
    }));
    const uint64_t ready_at = osal::System::get_uptime_ms();

    // Quiet: no pass, whatever else the cluster writes (the resync is
    // 1.5 s away: no longer wait to settle)
    osal::Thread::sleep_ms(200);
    const uint64_t quiet = dc.passes();
    const uint64_t revision = real->current_version();
    for (int i = 0; i < 10; ++i) {
        background_writes(*real, i);
        osal::Thread::sleep_ms(30);
    }
    osal::Thread::sleep_ms(200);
    // A host slow enough to reach the resync allows its one pass. The resync
    // counts from the pass that wrote readyReplicas, a poll before ready_at.
    const bool resync_due = osal::System::get_uptime_ms() - ready_at + 200 >= cfg.resync_interval_ms;
    assert(dc.passes() == quiet || (resync_due && dc.passes() == quiet + 1));
    assert(real->current_version() == revision + 30);   // the background writes, nothing of the controller

    // Scaled: the pods come within one reconcile interval (and a margin for a slow host)
    const uint64_t t0 = osal::System::get_uptime_ms();
    assert(call(h, api::HttpMethod::Patch, "/apis/apps/v1/namespaces/default/deployments/web", R"({"spec":{"replicas":3}})",
                "application/merge-patch+json").status_code == 200);
    assert(eventually([&] { return owned() == 3; }));
    std::cout << "  scaled to 3 in " << osal::System::get_uptime_ms() - t0 << " ms" << std::endl;
    assert(osal::System::get_uptime_ms() - t0 < 1000);

    // A deleted pod comes back
    std::vector<std::string> keys, jsons;
    real->list_extended("/registry/pods/", jsons, &keys);
    real->remove(keys[0]);
    assert(eventually([&] { return owned() == 3; }));

    // A change the controller misses is repaired by the resync
    osal::Thread::sleep_ms(200);
    const uint64_t before = dc.passes();
    store.muted = true;
    jsons.clear();
    keys.clear();
    real->list_extended("/registry/pods/", jsons, &keys);
    real->remove(keys[0]);
    store.muted = false;
    osal::Thread::sleep_ms(100);
    // Unless the resync landed in these 100 ms (a slow host), no pass saw the change
    if (dc.passes() == before) assert(owned() == 2);
    assert(eventually([&] { return owned() == 3; }, 3000));
    assert(dc.passes() > before);
    dc.stop();
    std::cout << "[PASS] test_deployment_loop" << std::endl;
}

void test_device_loop() {
    std::cout << "[RUN] test_device_loop" << std::endl;
    auto store = ram_store();
    api::RouteHandler h(*store);
    store->put("/registry/nodes/node-a", node_json("node-a", "", "up"), true);
    controller::DeviceControllerConfig cfg;
    cfg.reconcile_interval_ms = 50;
    cfg.resync_interval_ms = 60000;
    cfg.failed_retry_ms = 600;
    controller::DeviceController dc(*store, nullptr, cfg);
    assert(dc.start());
    assert(call(h, api::HttpMethod::Post, "/apis/kube32.io/v1/namespaces/default/devices",
                R"({"metadata":{"name":"temp"},"spec":{"driver":"chip-temp","nodeName":"node-a","activation":"Always"}})").status_code == 201);
    const std::string key = "/registry/pods/default/temp-driver";
    auto uid = [&] {
        std::string json;
        return store->get(key, json).ok() ? parse(json).get("metadata")->get_string("uid", "") : std::string();
    };
    assert(eventually([&] { return !uid().empty(); }));

    // Heartbeats are no change; a label, or a part discovery finds, is.
    // First the passes the Device's creation started end: the count holds
    // still for half a second
    const uint64_t quiet = settled_passes(dc);
    for (int i = 0; i < 10; ++i) {
        background_writes(*store, i);
        osal::Thread::sleep_ms(30);
    }
    osal::Thread::sleep_ms(200);
    assert(dc.passes() == quiet);
    const char* report = R"([{"bus":0,"address":"0x77","chip":"BME688","driver":"bme688"}])";
    store->put("/registry/nodes/node-a", node_json("node-a", "", "up", report), true);
    assert(eventually([&] {
        std::string d;
        return store->get("/registry/devices/default/bme688-node-a-b0-77", d).ok();
    }));

    // A failed driver pod is replaced when its wait is over, with nothing
    // else changing in between
    std::string json;
    store->get(key, json);
    models::JsonValue p = parse(json);
    const std::string failed_uid = p.get("metadata")->get_string("uid", "");
    p.set("status", parse(R"({"phase":"Failed","reason":"ErrImagePull","message":"not present"})"));
    store->put(key, p.to_string(), true);
    osal::Thread::sleep_ms(300);
    assert(uid() == failed_uid);
    assert(eventually([&] { const std::string u = uid(); return !u.empty() && u != failed_uid; }, 3000));
    dc.stop();
    std::cout << "[PASS] test_device_loop" << std::endl;
}

// An activation of an Idle Device makes a pass due at once, not after the
// shortest interval between passes; a use of a running driver makes none
void test_device_activation_loop() {
    std::cout << "[RUN] test_device_activation_loop" << std::endl;
    auto store = ram_store();
    api::RouteHandler h(*store);
    store->put("/registry/nodes/node-a", node_json("node-a", "", "up"), true);
    assert(call(h, api::HttpMethod::Post, "/apis/kube32.io/v1/namespaces/default/devices",
                R"({"metadata":{"name":"temp"},"spec":{"driver":"chip-temp","nodeName":"node-a"}})").status_code == 201);
    controller::DeviceControllerConfig cfg;
    cfg.reconcile_interval_ms = 10000;
    cfg.resync_interval_ms = 60000;
    controller::DeviceController dc(*store, nullptr, cfg);
    assert(dc.start());
    auto phase = [&] {
        std::string json;
        if (!store->get("/registry/devices/default/temp", json).ok()) return std::string();
        const models::JsonValue d = parse(json);
        return d.get("status") ? d.get("status")->get_string("phase", "") : std::string();
    };
    assert(eventually([&] { return phase() == "Idle"; }));
    const std::string key = "/registry/pods/default/temp-driver";
    std::string json;
    assert(!store->get(key, json).ok());
    osal::Thread::sleep_ms(100);
    const uint64_t t0 = osal::System::get_uptime_ms();
    dc.activate("default", "temp");
    assert(eventually([&] { return store->get(key, json).ok(); }, 1500));
    const uint64_t took = osal::System::get_uptime_ms() - t0;
    std::cout << "  driver pod created " << took << " ms after the activation" << std::endl;
    assert(took < 1500);
    // The driver exists: further uses only move the time of the last one
    const uint64_t quiet = settled_passes(dc);
    for (int i = 0; i < 5; ++i) dc.activate("default", "temp");
    osal::Thread::sleep_ms(300);
    assert(dc.passes() == quiet);
    dc.stop();
    std::cout << "[PASS] test_device_activation_loop" << std::endl;
}

void test_daemonset_loop() {
    std::cout << "[RUN] test_daemonset_loop" << std::endl;
    auto store = ram_store();
    api::RouteHandler h(*store);
    store->put("/registry/nodes/node-a", node_json("node-a", R"(,"board":"cardputer")", "up"), true);
    controller::WorkloadControllerConfig cfg;
    cfg.reconcile_interval_ms = 50;
    cfg.resync_interval_ms = 60000;
    controller::WorkloadController wc(*store, nullptr, cfg);
    assert(wc.start());
    assert(call(h, api::HttpMethod::Post, "/apis/apps/v1/namespaces/default/daemonsets",
                R"({"apiVersion":"apps/v1","kind":"DaemonSet","metadata":{"name":"hud"},"spec":{"selector":{"matchLabels":{"app":"hud"}},
                    "template":{"metadata":{"labels":{"app":"hud"}},"spec":{"nodeSelector":{"board":"cardputer"},
                    "containers":[{"name":"c","image":"wasm://embedded/echo"}]}}}})").status_code == 201);
    assert(eventually([&] { return pods(*store).size() == 1; }));
    const uint64_t quiet = settled_passes(wc);
    for (int i = 0; i < 10; ++i) {
        background_writes(*store, i);   // node-a without its label now: a change
        if (i == 0) {
            assert(eventually([&] { return pods(*store).empty(); }));
            osal::Thread::sleep_ms(200);
        }
    }
    assert(wc.passes() > quiet);
    // The binding triggers a pass which updates the DaemonSet's status.
    // The status write itself queues one more pass. Observe that pass
    // before attributing any further wakeup to a heartbeat.
    std::atomic<uint64_t> status_pass{0};
    const auto watch = store->watch("/registry/daemonsets/default/hud", [&](const storage::WatchEvent& event) {
        const auto ds = parse(event.json);
        const auto* status = ds.get("status");
        if (status && status->get_int("updatedNumberScheduled") == 1) status_pass.store(wc.passes());
    });
    store->put("/registry/nodes/node-b", node_json("node-b", R"(,"board":"cardputer")", "up"), true);
    assert(eventually([&] { return pods(*store).size() == 1; }));
    // No scheduler runs in this fixture. A pending Pod does not count as
    // updated until the scheduler has placed it on the requested board.
    auto bound = pods(*store).at(0);
    bound.get_mut("spec")->set("nodeName", parse("\"node-b\""));
    assert(store->put("/registry/pods/default/" + bound.get("metadata")->get_string("name"), bound.to_string(), true).ok());
    assert(eventually([&] {
        const auto written = status_pass.load();
        return written && wc.passes() > written;
    }));
    store->unwatch(watch);
    const uint64_t settled = wc.passes();
    for (int i = 0; i < 5; ++i) {
        store->put("/registry/nodes/node-b", node_json("node-b", R"(,"board":"cardputer")", "beat " + std::to_string(i)), true);
        osal::Thread::sleep_ms(30);
    }
    osal::Thread::sleep_ms(200);
    assert(wc.passes() == settled);
    wc.stop();
    std::cout << "[PASS] test_daemonset_loop" << std::endl;
}

} // namespace

int main() {
    test_time_sync_races();
    test_list_revision_race();
    test_controller_write_races();
    test_service_cache_revision();
    test_trigger();
    test_rollout();
    test_ready_window_between_passes();
    test_rollout_store_refusal();
    test_rollout_backoff();
    test_deployment_loop();
    test_device_loop();
    test_device_activation_loop();
    test_daemonset_loop();
    std::cout << "All reconcile loop tests passed" << std::endl;
    return 0;
}
