// DaemonSet policy and per-board updates with explicit controller time.
#include "api/route_handler.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"

#include <cassert>
#include <iostream>
#include <map>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string sets = "/apis/apps/v1/namespaces/default/daemonsets";
const std::string agent = sets + "/agent";
const std::string pods = "/registry/pods/default/";
constexpr auto surge = R"("minReadySeconds":5,"updateStrategy":{"type":"RollingUpdate","rollingUpdate":{"maxUnavailable":0,"maxSurge":"25%"}})";
constexpr auto v2 = R"({"spec":{"template":{"spec":{"containers":[{"name":"probe","image":"v2"}]}}}})";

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
    controller::WorkloadController controller{*store};

    explicit Cluster(int n = 2) {
        for (int i = 0; i < n; ++i) {
            const auto node = std::string(1, static_cast<char>('a' + i));
            assert(store->put("/registry/nodes/" + node,
                R"({"metadata":{"name":")" + node + R"(","labels":{"kubernetes.io/hostname":")" + node + R"("}}})", false).ok());
        }
    }
    api::HttpResponse call(HttpMethod method, const std::string& path, const std::string& body = "") {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(path, req.path, req.query_string);
        req.body = body;
        req.content_type = "application/merge-patch+json";
        return api.handle_request(req, arena);
    }
    api::HttpResponse create(const std::string& policy, const std::string& query = "") {
        return call(HttpMethod::Post, sets + query,
            R"({"metadata":{"name":"agent","generation":73,"uid":"forged"},"status":{"numberReady":9},"spec":{)" +
            (policy.empty() ? "" : policy + ",") +
            R"("selector":{"matchLabels":{"app":"agent"}},"template":{"metadata":{"labels":{"app":"agent"}},
             "spec":{"containers":[{"name":"probe","image":"v1"}]}}}})");
    }
    void at(uint64_t now_ms) { controller.reconcile_at(now_ms, 0); }
    JsonValue status() {
        auto r = call(HttpMethod::Get, agent + "/status");
        assert(r.status_code == 200);
        return *parse(r.body).get("status");
    }
    std::map<std::string, JsonValue> all() {
        std::map<std::string, JsonValue> result;
        assert(store->visit(pods, [&](const std::string& key, const std::string& json) {
            result.emplace(key, parse(json));
            return true;
        }).ok());
        return result;
    }
    std::string find(const std::string& board, const std::string& image) {
        for (const auto& [key, doc] : all()) {
            const auto* spec = doc.get("spec");
            if (spec->get("nodeSelector")->get_string("kubernetes.io/hostname") == board &&
                spec->get("containers")->arr_val.at(0).get_string("image") == image) return key;
        }
        return {};
    }
    void report(const std::string& key, const char* health = "True") {
        auto p = all().at(key);
        auto* spec = p.get_mut("spec");
        spec->set("nodeName", *spec->get("nodeSelector")->get("kubernetes.io/hostname"));
        p.set("status", parse(std::string(R"({"phase":"Running","conditions":[{"type":"Ready","status":")") + health + R"("}]})"));
        assert(store->put(key, p.to_string(), true).ok());
    }
    void ready_all() {
        for (const auto& [key, doc] : all()) report(key);
    }
    bool terminating(const std::string& key) {
        return all().at(key).get("metadata")->get("deletionTimestamp") != nullptr;
    }
    int retiring() {
        int count = 0;
        for (const auto& [key, doc] : all()) if (doc.get("metadata")->get("deletionTimestamp")) ++count;
        return count;
    }
};

void admission() {
    Cluster c;
    for (const auto* bad : {
            R"("minReadySeconds":-1)", R"("minReadySeconds":0.5)",
            R"("updateStrategy":{"type":"Recreate"})",
            R"("updateStrategy":{"type":"OnDelete","rollingUpdate":{}})",
            R"("updateStrategy":{"rollingUpdate":{"maxSurge":1}})",
            R"("updateStrategy":{"rollingUpdate":{"maxSurge":"-2%"}})",
            R"("updateStrategy":{"rollingUpdate":{"maxUnavailable":"101%"}})",
            R"("updateStrategy":{"rollingUpdate":{"maxUnavailable":"0%","maxSurge":0}})",
            R"("updateStrategy":{"rollingUpdate":{"maxUnavailable":1.25}})"})
        assert(c.create(bad).status_code == 422);
    assert(c.create(surge, "?dryRun=All").status_code == 201 && c.all().empty());
    auto created = c.create(surge);
    assert(created.status_code == 201);
    auto set = parse(created.body);
    assert(set.get("metadata")->get_int("generation") == 1 && set.get("metadata")->get_string("uid") != "forged");
    assert(!set.get("status"));
    assert(c.call(HttpMethod::Patch, agent, R"({"metadata":{"uid":"forged"}})").status_code == 409);
    for (auto* bad : {
            R"({"spec":{"template":{"spec":{"containers":[]}}}})",
            R"({"spec":{"template":{"spec":{"restartPolicy":"Never"}}}})",
            R"({"spec":{"template":{"spec":{"activeDeadlineSeconds":1}}}})",
            R"({"spec":{"selector":null}})",
            R"({"spec":{"selector":{"matchLabels":{"app":"other"}}}})",
            R"({"spec":{"template":{"metadata":{"labels":{"app":"other"}}}}})",
            R"({"metadata":{"namespace":"other"}})"})
        assert(c.call(HttpMethod::Patch, agent, bad).status_code == 422);
    c.at(0);
    auto changed = c.call(HttpMethod::Patch, agent, R"({"status":{"numberReady":100},"metadata":{"generation":90}})");
    assert(changed.status_code == 200 && parse(changed.body).get("metadata")->get_int("generation") == 1);
    assert(c.status().get_int("numberReady") == 0);
    assert(c.call(HttpMethod::Put, agent, created.body).status_code == 409);
}

void surge_handoff() {
    Cluster c;
    assert(c.create(surge).status_code == 201);
    c.at(0);
    c.ready_all();
    c.at(10);
    assert(c.status().get_int("numberReady") == 2 && c.status().get_int("numberAvailable") == 0);
    c.at(5010);
    assert(c.status().get_int("numberAvailable") == 2);
    const auto old = c.find("a", "v1");
    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(6000);
    const auto next = c.find("a", "v2");
    assert(!next.empty() && c.all().size() == 3 && !c.terminating(old));
    // One extra Pod is allowed, even while it waits for memory to bind.
    c.at(7000);
    assert(c.all().size() == 3 && c.retiring() == 0);
    assert(c.status().get_int("updatedNumberScheduled") == 0);
    c.report(next);
    c.at(7100);
    c.at(12099);
    assert(!c.terminating(old) && c.status().get_int("numberAvailable") == 2);
    c.report(next, "False");
    c.at(12100);
    c.report(next);
    c.at(12200);
    c.at(17199);
    assert(c.all().size() == 3 && !c.terminating(old));
    c.at(17200);
    assert(c.terminating(old) && c.retiring() == 1);
    c.at(17300);
    assert(c.all().size() == 3 && c.find("b", "v2").empty());
    assert(c.store->remove(old).ok());
    c.at(18000);
    const auto second = c.find("b", "v2");
    assert(!second.empty() && c.all().size() == 3);
    c.report(second);
    c.at(18001);
    assert(c.status().get_int("numberReady") == 2 && c.status().get_int("updatedNumberScheduled") == 1);
    c.at(23001);
    assert(c.terminating(c.find("b", "v1")));
    assert(c.store->remove(c.find("b", "v1")).ok());
    c.at(24000);
    const auto st = c.status();
    assert(c.all().size() == 2 && st.get_int("updatedNumberScheduled") == 2);
    assert(st.get_int("observedGeneration") == 2 && st.get_int("numberAvailable") == 2);
    assert(st.get_int("numberUnavailable") == 0 && st.get_int("currentNumberScheduled") == 2);
    auto version = c.store->current_version();
    c.at(25000);
    assert(c.store->current_version() == version);
}

void replace_after_stop() {
    Cluster c(4);
    assert(c.create(R"("minReadySeconds":2,"updateStrategy":{"rollingUpdate":{"maxUnavailable":"26%"}})").status_code == 201);
    c.at(0);
    c.ready_all();
    c.at(10);
    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(100);
    // A cold control plane starts fresh observations. Do not drop all
    // serving Pods while those observations mature.
    assert(c.retiring() == 0);
    c.at(2010);
    assert(c.retiring() == 2); // ceil(4 * .26)
    c.at(2100);
    assert(c.all().size() == 4 && c.retiring() == 2);
    assert(c.store->remove(c.find("a", "v1")).ok());
    c.at(2200);
    c.report(c.find("a", "v2"));
    c.at(2300);
    assert(c.status().get_int("numberReady") == 3 && c.status().get_int("numberUnavailable") == 2);
    c.at(4299);
    assert(c.retiring() == 1);
    c.at(4300);
    assert(c.retiring() == 2);
}

void on_delete_and_policy_switch() {
    Cluster c(1);
    assert(c.create(R"("updateStrategy":{"type":"OnDelete"})").status_code == 201);
    c.at(10);
    c.ready_all();
    const auto old = c.find("a", "v1");
    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(20);
    assert(c.all().size() == 1 && !c.terminating(old));
    assert(c.status().get_int("numberReady") == 1 && c.status().get_int("updatedNumberScheduled") == 0);
    assert(c.store->remove(old).ok());
    c.at(30);
    c.ready_all();
    const auto serving = c.find("a", "v2");
    assert(!serving.empty());
    // A replacement cannot bind beside an exclusive device. Changing
    // strategy must cancel that pending Pod before releasing the old one.
    assert(c.call(HttpMethod::Patch, agent, R"({"spec":{"updateStrategy":{"type":"RollingUpdate",
        "rollingUpdate":{"maxSurge":1,"maxUnavailable":0}},"template":{"metadata":{"labels":{"revision":"next"}}}}})")
        .status_code == 200);
    c.at(40);
    c.at(50);
    assert(c.all().size() == 2 && !c.terminating(serving));
    assert(c.call(HttpMethod::Patch, agent, R"({"spec":{"updateStrategy":{"rollingUpdate":null}}})").status_code == 200);
    c.at(60);
    assert(c.all().size() == 1 && !c.terminating(serving));
    c.at(70);
    assert(c.terminating(serving));
    assert(c.store->remove(serving).ok());
    c.at(80);
    assert(c.all().size() == 1 && !c.all().count(serving));
}

void failed_sensor_backoff() {
    Cluster c;
    assert(c.create("").status_code == 201);
    c.at(0);
    c.ready_all();
    const auto healthy = c.find("b", "v1");
    auto fail = [&] {
        const auto key = c.find("a", "v1");
        auto pod = c.all().at(key);
        pod.set("status", parse(R"({"phase":"Failed","reason":"ErrImagePull"})"));
        assert(c.store->put(key, pod.to_string(), true).ok());
        return key;
    };
    auto first = fail();
    c.at(100);
    c.at(5099);
    assert(c.all().count(first) && c.status().get_int("numberReady") == 1);
    c.at(5100);
    c.at(5101);
    const auto second = fail();
    assert(first != second);
    c.at(5200);
    c.at(15199);
    assert(c.all().count(second));
    c.at(15200);
    c.at(15201);
    assert(!c.all().count(second) && c.all().size() == 2);
    assert(c.find("b", "v1") == healthy && !c.terminating(healthy));
    c.report(c.find("a", "v1"));
    c.at(15300);
    assert(c.status().get_int("numberAvailable") == 2);
    auto after_recovery = fail();
    c.at(15400);
    c.at(20400);
    assert(!c.all().count(after_recovery));
}
} // namespace

int main() {
    admission();
    surge_handoff();
    replace_after_stop();
    on_delete_and_policy_switch();
    failed_sensor_backoff();
    std::cout << "[PASS] DaemonSet board updates\n";
}
