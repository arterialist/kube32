// policy/v1 admission and status, including a drain racing another drain.
#include "api/route_handler.hpp"
#include "controller/disruption_budget.hpp"
#include "controller/firmware_rollout_controller.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/migration.hpp"
#include "models/firmware.hpp"
#include "scheduler/scheduler.hpp"

#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string budgets = "/apis/policy/v1/namespaces/default/poddisruptionbudgets";
const std::string pods = "/api/v1/namespaces/default/pods/";
const std::string pdb = budgets + "/serve";
const std::string selector = R"("selector":{"matchLabels":{"app":"serve"}})";

JsonValue parse(const std::string& json) {
    JsonValue doc;
    std::string err;
    assert(models::parse_json(json, doc, err));
    return doc;
}

std::unique_ptr<storage::Store> ram() {
    storage::StoreOptions o;
    o.enable_flash_persistence = false;
    return storage::create_radix_store(o);
}

struct Cluster {
    std::unique_ptr<storage::Store> store{ram()};
    api::RouteHandler api{*store};
    controller::WorkloadController controller{*store};

    api::HttpResponse call(HttpMethod method, const std::string& url, const std::string& json = "", bool table = false) {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(url, req.path, req.query_string);
        req.as_table = table;
        req.content_type = "application/merge-patch+json";
        req.body = json;
        return api.handle_request(req, arena);
    }
    api::HttpResponse add(const std::string& fields, const std::string& name = "serve", const std::string& path = budgets) {
        return call(HttpMethod::Post, path,
                    R"({"apiVersion":"policy/v1","kind":"PodDisruptionBudget","metadata":{"name":")" + name +
                    R"("},"spec":{)" + fields + R"(},"status":{"disruptionsAllowed":100}})");
    }
    int patch(const std::string& body) { return call(HttpMethod::Patch, pdb, body).status_code; }
    JsonValue get(const std::string& url = pdb) {
        auto reply = call(HttpMethod::Get, url);
        assert(reply.status_code == 200);
        return parse(reply.body);
    }
    void replica(const std::string& name, bool ready = true, const std::string& owner = "", bool moves = false,
                 const std::string& phase = "Running", const std::string& label = "serve", const std::string& board = "board") {
        std::string refs;
        if (!owner.empty()) refs = R"(,"ownerReferences":[{"controller":true,"uid":"d-)" + owner +
            R"(","name":")" + owner + R"(","kind":"Deployment","apiVersion":"apps/v1"}])";
        const std::string pod = R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":")" + name +
            R"(","namespace":"default","uid":"id-)" + name + R"(","labels":{"app":")" + label + R"("})" + refs +
            (moves ? "" : R"(,"annotations":{"kube32.io/migration":"Never"})") +
            R"(},"spec":{"nodeName":")" + board + R"(","containers":[{"name":"app","image":"wasm://embedded/echo"}]},"status":{"phase":")" +
            phase + R"(","conditions":[{"type":"Ready","status":")" + (ready ? "True" : "False") + R"("}]}})";
        assert(store->put("/registry/pods/default/" + name, pod, true).ok());
    }
    void scale(const std::string& name, int replicas, const std::string& uid_prefix = "d-") {
        assert(store->put("/registry/deployments/default/" + name,
                          R"({"metadata":{"name":")" + name + R"(","uid":")" + uid_prefix + name +
                          R"("},"spec":{"replicas":)" + std::to_string(replicas) + "}}", true).ok());
    }
    api::HttpResponse evict(const std::string& name, bool dry = false) {
        return call(HttpMethod::Post, pods + name + "/eviction" + (dry ? "?dryRun=All" : ""), "{}");
    }
    JsonValue expect(int expected, int current, int desired, int allowed, const std::string& reason = "") {
        controller.reconcile();
        auto doc = get(pdb + "/status");
        const auto* st = doc.get("status");
        assert(st && st->get_int("observedGeneration") == doc.get("metadata")->get_int("generation"));
        assert(st->get_int("expectedPods", -1) == expected);
        assert(st->get_int("currentHealthy", -1) == current);
        assert(st->get_int("desiredHealthy", -1) == desired);
        assert(st->get_int("disruptionsAllowed", -1) == allowed);
        const auto& cond = st->get("conditions")->items().at(0);
        assert(cond.get_string("type") == "DisruptionAllowed");
        assert(cond.get_string("status") == (allowed ? "True" : "False"));
        assert(cond.get_string("reason") == (reason.empty() ? (allowed ? "SufficientPods" : "InsufficientPods") : reason));
        return *st;
    }
};

void api_and_validation() {
    Cluster c;
    assert(c.get("/apis/policy").get("preferredVersion")->get_string("groupVersion") == "policy/v1");
    assert(c.get("/apis/policy/v1").get("resources")->items().size() == 2);
    assert(c.get("/openapi/v3").get("paths")->get("apis/policy/v1"));
    assert(c.get("/openapi/v3/apis/policy/v1").get("paths")->get("/apis/policy/v1/namespaces/{namespace}/poddisruptionbudgets/{name}"));
    for (const auto* invalid : {"", R"("minAvailable":0,"maxUnavailable":1)", R"("minAvailable":-1)",
        R"("minAvailable":1.5)", R"("maxUnavailable":"1")", R"("maxUnavailable":"101%")", R"("minAvailable":"-1%")",
        R"("minAvailable":"%")", R"("minAvailable":"2.5%")", R"("minAvailable":0,"selector":{"matchLabels":[]})",
        R"("minAvailable":0,"unhealthyPodEvictionPolicy":"Allow")", R"("minAvailable":2147483648)"})
        assert(c.add(invalid).status_code == 422);
    assert(c.add(R"("minAvailable":1)", "../another").status_code == 422);
    assert(c.add(R"("minAvailable":1)", "test", budgets + "?dryRun=All").status_code == 201);
    assert(c.get(budgets).get("items")->items().empty());
    c.replica("one");
    auto created = c.add(R"("minAvailable":1)");
    assert(created.status_code == 201);
    auto original = parse(created.body);
    assert(!original.get("status") && !original.get("metadata")->get_string("resourceVersion").empty());
    c.expect(0, 0, 1, 0); // absent selector matches nothing
    assert(c.evict("one", true).status_code == 201);
    assert(c.patch(R"({"spec":{"selector":{}},"status":{"disruptionsAllowed":99}})") == 200);
    assert(c.evict("one").status_code == 429); // empty selector matches all, even before a pass
    auto st = c.expect(1, 1, 1, 0);
    uint64_t version = c.store->current_version();
    c.controller.reconcile();
    assert(c.store->current_version() == version); // no repeated writes
    assert(c.call(HttpMethod::Put, pdb, created.body).status_code == 409);
    assert(c.call(HttpMethod::Patch, pdb + "/status", "{}").status_code == 405);
    assert(c.patch(R"({"spec":{"minAvailable":"101%"}})") == 422);
    assert(c.patch(R"({"metadata":{"uid":"replacement"}})") == 409);
    assert(c.patch(R"({"metadata":{"name":"other"}})") == 422);
    assert(c.get().get("metadata")->get_int("generation") == 2);
    assert(c.get().get("status")->to_string() == st.to_string());
    auto table = parse(c.call(HttpMethod::Get, budgets, "", true).body);
    assert(table.get_string("kind") == "Table");
    const auto& cells = table.get("rows")->items().at(0).get("cells")->items();
    assert(cells[0].string() == "serve" && cells[1].string() == "1" && cells[2].string() == "N/A" && cells[3].string() == "0");
    assert(c.call(HttpMethod::Delete, pdb, R"({"preconditions":{"uid":"old"}})").status_code == 409);
    assert(c.call(HttpMethod::Delete, pdb).status_code == 200);
    assert(c.evict("one", true).status_code == 201);
}

void health_and_disruption() {
    Cluster c;
    c.replica("one");
    c.replica("two", false);
    c.replica("other", true, "", false, "Running", "other");
    assert(c.add(selector + R"(,"minAvailable":2)").status_code == 201);
    c.expect(2, 1, 2, 0);
    auto denied = c.evict("one");
    assert(denied.status_code == 429 && parse(denied.body).get_string("reason") == "TooManyRequests");
    assert(parse(denied.body).get("details")->get_int("retryAfterSeconds") == 1);
    assert(c.evict("two", true).status_code == 429);
    assert(c.evict("other", true).status_code == 201);
    assert(c.patch(R"({"spec":{"unhealthyPodEvictionPolicy":"AlwaysAllow"}})") == 200);
    assert(c.evict("two", true).status_code == 201);
    assert(c.evict("one", true).status_code == 429);
    assert(c.patch(R"({"spec":{"unhealthyPodEvictionPolicy":"IfHealthyBudget","minAvailable":1}})") == 200);
    assert(c.evict("two", true).status_code == 201);
    assert(c.evict("one", true).status_code == 429);
    c.replica("two");
    c.expect(2, 2, 1, 1);
    assert(c.evict("two", true).status_code == 201);
    assert(c.evict("one").status_code == 201);
    assert(c.evict("one").status_code == 201); // duplicate on a terminating Pod
    assert(c.evict("two").status_code == 429); // stored value still says 1
    c.expect(2, 1, 1, 0);
    for (const auto* phase : {"Pending", "Succeeded", "Failed"}) {
        c.replica(phase, false, "", false, phase);
        assert(c.evict(phase, true).status_code == 201);
    }
    assert(c.call(HttpMethod::Post, "/api/v1/namespaces", R"({"metadata":{"name":"other"}})").status_code == 201);
    assert(c.add(R"("selector":{},"minAvailable":1)", "overlap", "/apis/policy/v1/namespaces/other/poddisruptionbudgets").status_code == 201);
    assert(c.evict("two").status_code == 429);
    assert(c.add(R"("selector":{"matchExpressions":[{"key":"app","operator":"In","values":["serve"]}]},"minAvailable":0)", "more").status_code == 201);
    assert(c.get("/apis/policy/v1/poddisruptionbudgets").get("items")->items().size() == 3);
    assert(c.evict("two").status_code == 500);
    assert(c.call(HttpMethod::Delete, pods + "two", R"({"gracePeriodSeconds":0})").status_code == 200);
}

void scale_and_rounding() {
    Cluster c;
    c.scale("api", 3);
    c.replica("a", true, "api");
    c.replica("b", true, "api");
    assert(c.add(selector + R"(,"minAvailable":"50%")").status_code == 201);
    c.expect(3, 2, 2, 0);
    assert(c.evict("a", true).status_code == 429);
    assert(c.patch(R"({"spec":{"minAvailable":null,"maxUnavailable":"50%"}})") == 200);
    c.expect(3, 2, 1, 1);
    assert(c.evict("a", true).status_code == 201);
    c.scale("api", 5);
    assert(c.evict("a", true).status_code == 429);
    c.expect(5, 2, 2, 0);
    c.scale("worker", 2);
    c.replica("c", true, "worker");
    c.expect(7, 3, 3, 0);
    c.scale("api", 2);
    c.expect(4, 3, 2, 1);
    c.scale("worker", 2, "other-"); // same name, different owner identity
    c.expect(0, 3, 0, 0, "SyncFailed");
    assert(c.evict("c").status_code == 429);
    c.replica("c");
    c.expect(0, 3, 0, 0, "SyncFailed");
    assert(c.patch(R"({"spec":{"maxUnavailable":null,"minAvailable":2}})") == 200);
    c.expect(3, 3, 2, 1);
}

void concurrent_drain(bool movable) {
    Cluster c;
    for (int i = 0; i < 8; ++i) c.replica("p" + std::to_string(i), true, "", movable);
    assert(c.add(selector + R"(,"minAvailable":7)").status_code == 201);
    c.expect(8, 8, 7, 1);
    std::atomic<int> waiting{0}, admitted{0}, denied{0}, index{-1};
    std::vector<std::thread> draining;
    for (int i = 0; i < 8; ++i) {
        draining.emplace_back([&, i]() {
            ++waiting;
            while (waiting < 8) std::this_thread::yield();
            auto result = c.evict("p" + std::to_string(i));
            if (result.status_code == 201) { ++admitted; index = i; }
            else if (result.status_code == 429) ++denied;
        });
    }
    for (auto& th : draining) th.join();
    assert(admitted == 1 && denied == 7);
    const auto source = "p" + std::to_string(index.load());
    assert(c.evict(source).status_code == 201);
    auto st = c.expect(8, 7, 7, 0);
    if (movable) {
        assert(st.get("disruptedPods") && st.get("disruptedPods")->get(source));
        assert(!c.get(pods + source).get("metadata")->get("deletionTimestamp"));
        std::vector<std::string> values, keys;
        assert(c.store->list_extended(models::kCheckpointPrefix, values, &keys).ok() && keys.size() == 1);
        auto ck = parse(values[0]);
        ck.get_mut("status")->set("phase", parse(R"("Failed")"));
        assert(c.store->put(keys[0], ck.to_string(), true).ok());
        c.expect(8, 8, 7, 1);
        assert(c.evict(source).status_code == 201);
        c.expect(8, 7, 7, 0);
        auto replacement = c.get(pods + source);
        replacement.get_mut("metadata")->set("uid", parse(R"("successor")"));
        assert(c.store->put("/registry/pods/default/" + source, replacement.to_string(), true).ok());
        c.expect(8, 8, 7, 1);
    }
}

struct MaintenanceCluster : Cluster {
    const std::string rollouts = "/apis/kube32.io/v1/firmwarerollouts";
    const std::string rollout = rollouts + "/upgrade";
    const std::string sha = std::string(64, 'b');
    const std::string select_s3 = R"(,"nodeSelector":{"kube32.io/chip":"esp32s3"})";

    controller::FirmwareRolloutController firmware() {
        return {*store, [this] {
            api::StagedFirmware staged;
            staged.phase = "Staged";
            staged.sha256 = sha;
            staged.size = 3000000;
            return staged;
        }, {15000, "esp32s3"}};
    }

    void node(const std::string& name, const std::string& chip = "esp32s3", bool ready = true, const std::string& uid = "") {
        const std::string raw = R"({"kind":"Node","metadata":{"name":")" + name +
            R"(","uid":")" + (uid.empty() ? "id-" + name : uid) + R"(","labels":{"kube32.io/chip":")" + chip +
            R"("},"annotations":{"kube32.io/firmware-chip":")" + chip + R"(","kube32.io/firmware-slot-bytes":")" +
            (chip == "esp32s3" ? "3407872" : "0") + R"(","kube32.io/firmware-state":"Confirmed"}},)"
            R"("status":{"conditions":[{"type":"Ready","status":")" + (ready ? "True" : "False") + R"("}]}})";
        assert(store->put("/registry/nodes/" + name, raw, true).ok());
    }
    std::string target(const std::string& node) {
        return get("/api/v1/nodes/" + node).get("metadata")->get("annotations")->get_string(models::kAnnotationFirmwareTarget);
    }
    int update(const std::string& fields, const std::string& name = "upgrade") {
        return call(HttpMethod::Post, rollouts, R"({"metadata":{"name":")" + name +
            R"(","uid":"forged","generation":100},"spec":{"sha256":")" + sha + '"' + fields +
            R"(},"status":{"phase":"Complete","totalNodes":66}})").status_code;
    }
    JsonValue expect_phase(const char* phase) {
        auto obj = get(rollout);
        const auto& status = *obj.get("status");
        if (status.get_string("phase") != phase) std::cerr << obj.to_string() << '\n';
        assert(status.get_string("phase") == phase);
        assert(status.get_int("observedGeneration") == obj.get("metadata")->get_int("generation"));
        return status;
    }
};

void firmware_selection() {
    MaintenanceCluster c;
    c.node("board");
    c.node("other");
    c.node("small", "esp32c3");
    for (auto spec : {R"(,"nodeSelctor":{"a":"b"})", R"(,"nodeSelector":null)", R"(,"nodeSelector":{})",
                      R"(,"nodeSelector":{"role":5})", R"(,"paused":"false")", R"(,"nodeTimeoutSeconds":0)",
                      R"(,"nodeTimeoutSeconds":1.5)", R"(,"nodeTimeoutSeconds":2147483648)"})
        assert(c.update(spec) == 422);
    assert(c.update(c.select_s3 + R"(,"paused":true)") == 201);
    const auto created = c.get(c.rollout);
    assert(!created.get("status") && created.get("metadata")->get_string("uid") != "forged");
    assert(created.get("metadata")->get_int("generation") == 1);
    assert(c.update(c.select_s3, "aaa") == 409);
    auto mutate = [&](const std::string& patch) { return c.call(HttpMethod::Patch, c.rollout, patch).status_code; };
    assert(mutate(R"({"spec":{"nodeSelector":null}})") == 422);
    assert(mutate(R"({"spec":{"nodeSelector":{"extra":"k"}}})") == 422);
    assert(mutate(R"({"spec":{"sha256":")" + std::string(64, 'd') + R"("}})") == 422);
    assert(mutate(R"({"spec":{"nodeTimeoutSeconds":-1}})") == 422);
    assert(mutate(R"({"metadata":{"uid":"different"}})") == 409);
    c.firmware().reconcile(100);
    const auto paused = c.expect_phase("Paused");
    assert(paused.get_int("totalNodes") == 2 && !paused.get("targets")->get("small"));
    const auto revision = c.store->current_version();
    c.firmware().reconcile(1000);
    assert(c.store->current_version() == revision);
    assert(c.call(HttpMethod::Put, c.rollout, created.to_string()).status_code == 409);
    assert(mutate(R"({"spec":{"paused":false},"status":{"phase":"Complete","targets":{}}})") == 200);
    assert(c.get(c.rollout).get("status")->get_string("phase") == "Paused");
    c.node("aaa");  // would be first if the controller reselected after reboot
    c.firmware().reconcile(2000);
    assert(c.expect_phase("Progressing").get_int("totalNodes") == 2);
    assert(c.target("board") == c.sha && c.target("aaa").empty() && c.target("small").empty());
    assert(mutate(R"({"spec":{"paused":true}})") == 200);
    c.firmware().reconcile(2100);
    assert(c.expect_phase("Progressing").get_string("node") == "board");
    assert(c.target("board") == c.sha && c.target("other").empty());
    assert(c.call(HttpMethod::Patch, "/api/v1/nodes/board", R"({"metadata":{"annotations":{"kube32.io/firmware-sha256":")" +
                  c.sha + R"("}}})").status_code == 200);
    c.firmware().reconcile(2200);
    assert(c.expect_phase("Paused").get_int("updatedNodes") == 1);
    assert(c.target("other").empty());
    c.node("other", "esp32s3", true, "replacement");
    assert(mutate(R"({"spec":{"paused":false}})") == 200);
    c.firmware().reconcile(2400);
    assert(c.expect_phase("Failed").get_string("node") == "other");
    assert(c.target("other").empty());
    // Terminal history does not shadow another rollout. No match fails
    // explicitly and must never be treated as a cluster-wide request.
    assert(c.update(R"(,"nodeSelector":{"site":"missing"})", "zz") == 201);
    c.firmware().reconcile(2600);
    assert(c.get(c.rollouts + "/zz").get("status")->get_string("phase") == "Failed");
    assert(c.target("aaa").empty());
}

void firmware_availability() {
    MaintenanceCluster c;
    c.node("board", "esp32s3", false);
    c.node("small", "esp32c3");
    c.replica("first");
    c.replica("second");
    c.replica("remote", true, "", false, "Running", "serve", "small");
    assert(c.add(selector + R"(,"minAvailable":2)").status_code == 201);
    assert(c.update(c.select_s3) == 201);
    auto fw = c.firmware();
    fw.reconcile(100);
    assert(c.expect_phase("Blocked").get_string("message").find("Ready") != std::string::npos);
    c.node("board");
    c.expect(3, 3, 2, 1);
    assert(c.evict("first", true).status_code == 201);
    fw.reconcile(200);
    assert(c.expect_phase("Blocked").get_string("message").find("default/serve") != std::string::npos);
    assert(c.target("board").empty());
    assert(c.patch(R"({"spec":{"minAvailable":1}})") == 200);
    fw.reconcile(50000); // time blocked is not charged against the reboot
    assert(c.expect_phase("Progressing").get_string("node") == "board");
    assert(c.target("board") == c.sha);
    c.expect(3, 1, 1, 0);
    assert(c.evict("remote").status_code == 429);
    assert(c.evict("first").status_code == 429);
    scheduler::NodeSchedulablePredicate predicate;
    std::string reason;
    auto allows = [&] { return predicate.evaluate("{}", c.get("/api/v1/nodes/board").to_string(), {}, {}, {}, reason); };
    assert(!allows() && reason.find("firmware") != std::string::npos);
    assert(c.call(HttpMethod::Patch, c.rollout, R"({"spec":{"paused":true}})").status_code == 200);
    fw.reconcile(65001); // pause does not hide a failed or timed-out update
    c.expect_phase("Failed");
    assert(c.target("board").empty() && allows());
    c.expect(3, 3, 1, 2);
}

void firmware_drain_race() {
    MaintenanceCluster c;
    c.node("board");
    c.node("remote", "esp32c3");
    c.replica("a");
    c.replica("b", true, "", true, "Running", "serve", "remote");
    assert(c.add(selector + R"(,"minAvailable":1)").status_code == 201);
    assert(c.update(c.select_s3) == 201);
    auto fw = c.firmware();
    std::atomic<int> waiting{0};
    int code = 0;
    auto start = [&] {
        ++waiting;
        while (waiting < 2) std::this_thread::yield();
    };
    std::thread drain([&] { start(); code = c.evict("b").status_code; });
    start();
    fw.reconcile(100);
    drain.join();
    if (code == 201) {
        assert(c.target("board").empty());
        c.expect_phase("Blocked");
    } else {
        assert(code == 429 && c.target("board") == c.sha);
        c.expect_phase("Progressing");
    }
    c.expect(2, 1, 1, 0);
}

} // namespace

int main() {
    api_and_validation();
    health_and_disruption();
    scale_and_rounding();
    concurrent_drain(false);
    concurrent_drain(true);
    firmware_selection();
    firmware_availability();
    firmware_drain_race();
    std::cout << "[PASS] policy/v1 PodDisruptionBudgets, concurrent drains and outstanding moves\n";
}
