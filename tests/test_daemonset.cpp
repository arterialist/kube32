// DaemonSet policy and per-board updates with explicit controller time.
#include "api/route_handler.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/daemonset.hpp"

#include <cassert>
#include <iostream>
#include <map>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string sets = "/apis/apps/v1/namespaces/default/daemonsets";
const std::string agent = sets + "/agent";
const std::string revisions = "/apis/apps/v1/namespaces/default/controllerrevisions";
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
                spec->get("containers")->items().at(0).get_string("image") == image) return key;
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
            R"("revisionHistoryLimit":-1)", R"("revisionHistoryLimit":1.5)",
            R"("revisionHistoryLimit":"1")", R"("revisionHistoryLimit":2147483648)",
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

std::map<int64_t, JsonValue> history(Cluster& c) {
    auto response = c.call(HttpMethod::Get, revisions + "?labelSelector=app%3Dagent");
    assert(response.status_code == 200);
    auto list = parse(response.body);
    assert(list.get_string("kind") == "ControllerRevisionList");
    std::map<int64_t, JsonValue> result;
    for (auto& doc : list.get_mut("items")->mutable_items()) {
        auto n = doc.get_int("revision");
        assert(n > 0 && result.emplace(n, std::move(doc)).second);
    }
    return result;
}

void revision_history() {
    Cluster c(1);
    auto created = c.create(R"("updateStrategy":{"type":"OnDelete"},"revisionHistoryLimit":0)");
    assert(created.status_code == 201);
    assert(c.call(HttpMethod::Patch, agent,
                  R"({"metadata":{"annotations":{"kubernetes.io/change-cause":"factory setup"}}})").status_code == 200);
    c.at(0);
    const auto original = history(c).at(1);
    assert(models::has_owner(original, "DaemonSet", parse(created.body).get("metadata")->get_string("uid")));
    const auto& meta = *original.get("metadata");
    assert(meta.get("annotations")->get_string("kubernetes.io/change-cause") == "factory setup");
    const auto path = revisions + "/" + meta.get_string("name");
    assert(c.call(HttpMethod::Post, revisions, "{}").status_code == 405);
    for (auto verb : {HttpMethod::Put, HttpMethod::Patch, HttpMethod::Delete})
        assert(c.call(verb, path, "{}").status_code == 405);
    assert(c.call(HttpMethod::Get, path).status_code == 200);
    const auto* tmpl = original.get("data")->get("spec")->get("template");
    assert(tmpl->get_string("$patch") == "replace");
    auto first = c.find("a", "v1");
    assert(!first.empty());
    const auto hash = meta.get("labels")->get_string(models::kRevisionLabel);
    assert(!hash.empty() && c.all().at(first).get("metadata")->get("labels")->get_string(models::kRevisionLabel) == hash);
    c.at(10);
    assert(history(c).at(1).get("metadata")->get_string("resourceVersion") == meta.get_string("resourceVersion"));

    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(20);
    assert(history(c).size() == 2 && !c.terminating(first));  // OnDelete keeps the running template
    // Reordered JSON fields still identify revision 1. Rollback promotes
    // it to revision 3 without recreating the Pod or leaving a duplicate.
    assert(c.call(HttpMethod::Patch, agent,
                  R"({"spec":{"template":{"spec":{"containers":[{"image":"v1","name":"probe"}]}}}})").status_code == 200);
    c.at(30);
    const auto items = history(c);
    assert(items.size() == 1 && items.at(3).get("metadata")->get_string("uid") == meta.get_string("uid"));
    assert(c.find("a", "v1") == first && !c.terminating(first));
    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(40);
    assert(history(c).size() == 2);
    assert(c.store->remove(first).ok());
    c.at(50);
    assert(!c.find("a", "v2").empty() && history(c).size() == 1 && history(c).count(4));
}

void revision_quota_and_recreation() {
    Cluster c(1);
    const std::string quotas = "/api/v1/namespaces/default/resourcequotas";
    assert(c.call(HttpMethod::Post, quotas,
                  R"({"metadata":{"name":"history"},"spec":{"hard":{"count/controllerrevisions.apps":"1"}}})").status_code == 201);
    assert(c.create("").status_code == 201);
    c.at(0);
    c.ready_all();
    const auto first = c.find("a", "v1");
    const auto old = history(c).at(1);
    assert(c.call(HttpMethod::Patch, agent, v2).status_code == 200);
    c.at(10);
    assert(history(c).size() == 1 && c.all().size() == 1 && !c.terminating(first));
    assert(c.call(HttpMethod::Delete, quotas + "/history").status_code == 200);
    c.at(20);
    assert(history(c).count(2) && c.terminating(first));
    // Recreate before the next sweep. Neither the old revision nor a
    // draining Pod may be adopted by a new owner with the same name.
    assert(c.call(HttpMethod::Delete, agent).status_code == 200);
    auto fresh = c.create("");
    assert(fresh.status_code == 201);
    c.at(30);
    auto items = history(c);
    assert(items.size() == 1 && models::has_owner(items.at(1), "DaemonSet", parse(fresh.body).get("metadata")->get_string("uid")));
    assert(items.at(1).get("metadata")->get_string("name") != old.get("metadata")->get_string("name"));
    assert(c.call(HttpMethod::Delete, agent).status_code == 200);
    c.at(40);
    assert(history(c).empty());
}

void bounded_history() {
    Cluster c(0);
    assert(c.create("").status_code == 201);
    c.at(0);
    for (int i = 2; i <= 13; ++i) {
        auto image = R"({"spec":{"template":{"spec":{"containers":[{"name":"probe","image":"v)" +
            std::to_string(i) + R"("}]}}}})";
        assert(c.call(HttpMethod::Patch, agent, image).status_code == 200);
        c.at(i);
    }
    auto items = history(c);
    assert(items.size() == 11 && items.count(3) && items.count(13));
    assert(c.call(HttpMethod::Patch, agent, R"({"spec":{"revisionHistoryLimit":1}})").status_code == 200);
    c.at(20);
    items = history(c);
    assert(items.size() == 2 && items.count(12) && items.count(13));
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
    revision_history();
    revision_quota_and_recreation();
    bounded_history();
    surge_handoff();
    replace_after_stop();
    on_delete_and_policy_switch();
    failed_sensor_backoff();
    std::cout << "[PASS] DaemonSet board updates\n";
}
