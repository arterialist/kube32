// policy/v1 admission and status, including a drain racing another drain.
#include "api/route_handler.hpp"
#include "controller/disruption_budget.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/migration.hpp"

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
                 const std::string& phase = "Running", const std::string& label = "serve") {
        std::string refs;
        if (!owner.empty()) refs = R"(,"ownerReferences":[{"controller":true,"uid":"d-)" + owner +
            R"(","name":")" + owner + R"(","kind":"Deployment","apiVersion":"apps/v1"}])";
        const std::string pod = R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":")" + name +
            R"(","namespace":"default","uid":"id-)" + name + R"(","labels":{"app":")" + label + R"("})" + refs +
            (moves ? "" : R"(,"annotations":{"kube32.io/migration":"Never"})") +
            R"(},"spec":{"nodeName":"board","containers":[{"name":"app","image":"wasm://embedded/echo"}]},"status":{"phase":")" +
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
        const auto& cond = st->get("conditions")->arr_val.at(0);
        assert(cond.get_string("type") == "DisruptionAllowed");
        assert(cond.get_string("status") == (allowed ? "True" : "False"));
        assert(cond.get_string("reason") == (reason.empty() ? (allowed ? "SufficientPods" : "InsufficientPods") : reason));
        return *st;
    }
};

void api_and_validation() {
    Cluster c;
    assert(c.get("/apis/policy").get("preferredVersion")->get_string("groupVersion") == "policy/v1");
    assert(c.get("/apis/policy/v1").get("resources")->arr_val.size() == 2);
    assert(c.get("/openapi/v3").get("paths")->get("apis/policy/v1"));
    assert(c.get("/openapi/v3/apis/policy/v1").get("paths")->get("/apis/policy/v1/namespaces/{namespace}/poddisruptionbudgets/{name}"));
    for (const auto* invalid : {"", R"("minAvailable":0,"maxUnavailable":1)", R"("minAvailable":-1)",
        R"("minAvailable":1.5)", R"("maxUnavailable":"1")", R"("maxUnavailable":"101%")", R"("minAvailable":"-1%")",
        R"("minAvailable":"%")", R"("minAvailable":"2.5%")", R"("minAvailable":0,"selector":{"matchLabels":[]})",
        R"("minAvailable":0,"unhealthyPodEvictionPolicy":"Allow")", R"("minAvailable":2147483648)"})
        assert(c.add(invalid).status_code == 422);
    assert(c.add(R"("minAvailable":1)", "../another").status_code == 422);
    assert(c.add(R"("minAvailable":1)", "test", budgets + "?dryRun=All").status_code == 201);
    assert(c.get(budgets).get("items")->arr_val.empty());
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
    const auto& cells = table.get("rows")->arr_val.at(0).get("cells")->arr_val;
    assert(cells[0].str_val == "serve" && cells[1].str_val == "1" && cells[2].str_val == "N/A" && cells[3].str_val == "0");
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
    assert(c.add(R"("selector":{},"minAvailable":1)", "overlap", "/apis/policy/v1/namespaces/other/poddisruptionbudgets").status_code == 201);
    assert(c.evict("two").status_code == 429);
    assert(c.add(R"("selector":{"matchExpressions":[{"key":"app","operator":"In","values":["serve"]}]},"minAvailable":0)", "more").status_code == 201);
    assert(c.get("/apis/policy/v1/poddisruptionbudgets").get("items")->arr_val.size() == 3);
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

} // namespace

int main() {
    api_and_validation();
    health_and_disruption();
    scale_and_rounding();
    concurrent_drain(false);
    concurrent_drain(true);
    std::cout << "[PASS] policy/v1 PodDisruptionBudgets, concurrent drains and outstanding moves\n";
}
