// Topology and label selection on a cluster small enough to fit a board.
#include "api/route_handler.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/placement.hpp"
#include "scheduler/scheduler.hpp"

#include <cassert>
#include <iostream>
#include <string>

using namespace kube32;

namespace {

models::JsonValue parse(const std::string& json) {
    models::JsonValue result;
    std::string error;
    const auto ok = models::parse_json(json, result, error);
    if (!ok) std::cerr << error << ": " << json << std::endl;
    assert(ok);
    return result;
}

const std::string app = R"({"app":"probe","revision":"blue"})";
const std::string selector = R"({"matchLabels":{"app":"probe"}})";

std::string rule(const std::string& key = "zone", const std::string& action = "DoNotSchedule",
                 const std::string& extra = "", const std::string& match = selector) {
    return R"({"maxSkew":1,"topologyKey":")" + key + R"(","whenUnsatisfiable":")" + action +
           R"(","labelSelector":)" + match + extra + "}";
}

std::string manifest(const std::string& rules, const std::string& extra = "", const std::string& labels = app,
                     const std::string& ns = "default") {
    return R"({"metadata":{"name":"new","namespace":")" + ns + R"(","labels":)" + labels +
           R"(},"spec":{"containers":[{"name":"c","image":"wasm://embedded/echo:v1"}],"topologySpreadConstraints":[)" +
           rules + "]" + extra + "}}";
}

struct Cluster {
    std::unique_ptr<storage::Store> store = storage::create_radix_store(storage::StoreOptions{"", false});
    std::unique_ptr<scheduler::Scheduler> scheduler = scheduler::create_scheduler(*store);

    void node(const std::string& name, const std::string& zone, const std::string& spec = "{}", int memory = 1024) {
        std::string json = R"({"metadata":{"name":")" + name + R"(","labels":{"kubernetes.io/hostname":")" + name +
                           "\"" + (zone.empty() ? "" : R"(,"zone":")" + zone + "\"") + R"(}},"spec":)" + spec +
                           R"(,"status":{"conditions":[{"type":"Ready","status":"True"}],"allocatable":{"memory":")" +
                           std::to_string(memory) + "Ki\"}}}";
        assert(store->put("/registry/nodes/" + name, json, true).ok());
    }

    void bound(const std::string& name, const std::string& board, const std::string& labels = app,
               const std::string& ns = "default", const std::string& phase = "Running", bool deleting = false,
               const std::string& extra = "") {
        const auto pod = R"({"metadata":{"name":")" + name + R"(","namespace":")" + ns + R"(","labels":)" + labels +
                         (deleting ? R"(,"deletionTimestamp":"2026-01-02T03:04:05Z")" : "") +
                         R"(},"spec":{"nodeName":")" + board + R"(","containers":[{}])" + extra +
                         R"(},"status":{"phase":")" + phase + "\"}}";
        assert(store->put("/registry/pods/" + ns + "/" + name, pod, true).ok());
    }

    scheduler::ScheduleResult pick(const std::string& pod) {
        const auto doc = parse(pod);
        assert(models::validate_pod_placement(*doc.get("spec")).empty());
        return scheduler->pick_node(pod, "");
    }
};

void spread_across_zones() {
    Cluster c;
    c.node("a", "west");
    c.node("b", "west");
    c.node("c", "east");
    c.node("d", "");
    c.bound("first", "a", app, "default", "Pending");
    c.bound("wrong-app", "c", R"({"app":"clock"})");
    c.bound("other-ns", "c", app, "tools");
    c.bound("old", "c", app, "default", "Succeeded");
    c.bound("stopping", "c", app, "default", "Running", true);
    const auto pod = manifest(rule());
    assert(c.pick(pod).target_node == "c");
    // A full zone still counts. An unlabeled board cannot satisfy a hard key.
    c.node("c", "east", "{}", 64);
    const auto blocked = c.pick(pod);
    assert(!blocked.scheduled);
    assert(blocked.failure_reason.find("2 node(s) didn't match pod topology spread constraints") != std::string::npos);
    assert(blocked.failure_reason.find("missing required label") != std::string::npos);
    assert(blocked.failure_reason.find("Insufficient memory") != std::string::npos);
    assert(c.pick(manifest(rule("zone", "ScheduleAnyway"))).target_node == "b");

    // Two hard constraints: count all replicas in the zone and also
    // spread within each zone. The board without a zone never contributes.
    c.node("c", "east");
    c.bound("second", "c");
    assert(c.pick(manifest(rule() + "," + rule("kubernetes.io/hostname"))).target_node == "b");
    c.bound("third", "b");
    c.node("d", "east");
    assert(c.pick(manifest(rule() + "," + rule("kubernetes.io/hostname"))).target_node == "d");
}

void domain_inclusion() {
    Cluster c;
    c.node("a", "west");
    c.bound("first", "a");
    assert(c.pick(manifest(rule())).target_node == "a");
    assert(!c.pick(manifest(rule("zone", "DoNotSchedule", R"(,"minDomains":2)"))).scheduled);
    c.node("b", "east", R"({"taints":[{"key":"reserve","effect":"NoSchedule"}]})");
    // The default includes tainted boards in the skew calculation.
    assert(!c.pick(manifest(rule())).scheduled);
    assert(c.pick(manifest(rule("zone", "DoNotSchedule", R"(,"nodeTaintsPolicy":"Honor")"))).target_node == "a");
    const std::string pin = R"(,"nodeSelector":{"zone":"west"})";
    assert(c.pick(manifest(rule(), pin)).target_node == "a");
    assert(!c.pick(manifest(rule("zone", "DoNotSchedule", R"(,"nodeAffinityPolicy":"Ignore")"), pin)).scheduled);
    assert(c.pick(manifest(rule(), R"(,"tolerations":[{"operator":"Exists"}])")).target_node == "b");
    // If the incoming Pod doesn't match its selector it won't add to the skew.
    assert(c.pick(manifest(rule(), "", R"({"app":"clock"})")).target_node == "a");
}

void soft_and_revisions() {
    Cluster c;
    c.node("a", "west");
    c.node("b", "east");
    c.bound("blue", "a");
    c.bound("green", "b", R"({"app":"probe","revision":"green"})");
    const std::string match = R"({"matchExpressions":[{"key":"app","operator":"In","values":["probe","sensor"]},
        {"key":"test","operator":"DoesNotExist"},{"key":"other","operator":"NotIn","values":["stale"]}]})";
    const auto grouped = rule("zone", "ScheduleAnyway", R"(,"matchLabelKeys":["revision","absent"])", match);
    assert(c.pick(manifest(grouped)).target_node == "b");
    assert(c.pick(manifest(rule("zone", "ScheduleAnyway"))).target_node == "a");
    assert(c.pick(manifest(rule("zone", "DoNotSchedule", R"(,"matchLabelKeys":["revision"])", match))).target_node == "b");
    c.node("b", "east", R"({"unschedulable":true})");
    assert(c.pick(manifest(grouped)).target_node == "a");
}

void preview_move() {
    Cluster c;
    c.node("a", "west");
    c.node("b", "east");
    c.bound("other", "b");
    auto pod = parse(manifest(rule()));
    auto& meta = *pod.get_mut("metadata");
    meta.set("uid", parse(R"("original")"));
    pod.get_mut("spec")->set("nodeName", parse(R"("a")"));
    assert(c.store->put("/registry/pods/default/new", pod.to_string(), true).ok());
    pod.get_mut("spec")->set("nodeName", parse(R"("")"));
    // Removing the west binding would leave all replicas in east.
    assert(!c.scheduler->pick_node(pod.to_string(), "a").scheduled);
    // A new UID must still see both existing reservations.
    meta.set("uid", parse(R"("new")"));
    assert(c.scheduler->pick_node(pod.to_string(), "a").target_node == "b");
}

std::string peer(const std::string& match, const std::string& domain = "kubernetes.io/hostname", const std::string& extra = "") {
    return R"({"topologyKey":")" + domain + R"(","labelSelector":)" + match + extra + "}";
}

std::string required(const std::string& terms, bool anti = false) {
    return std::string(R"(,"affinity":{")") + (anti ? "podAntiAffinity" : "podAffinity") +
           R"(":{"requiredDuringSchedulingIgnoredDuringExecution":[)" + terms + "]}}";
}

std::string preferred(const std::string& term, int weight, bool anti = false) {
    return std::string(R"(,"affinity":{")") + (anti ? "podAntiAffinity" : "podAffinity") +
           R"(":{"preferredDuringSchedulingIgnoredDuringExecution":[{"weight":)" + std::to_string(weight) +
           R"(,"podAffinityTerm":)" + term + "}]}}";
}

void peer_placement() {
    Cluster c;
    c.node("a", "west");
    c.node("b", "east");
    c.node("c", "east");
    const auto driver = R"({"matchLabels":{"role":"driver"}})";
    const auto input = R"({"role":"driver","app":"probe","revision":"red"})";
    const auto local = manifest("", required(peer(driver)));
    assert(!c.pick(local).scheduled);
    // A first replica matching its own terms can bootstrap, but a second
    // one must use the domain the first occupies.
    const auto self = manifest("", required(peer(selector)));
    assert(c.pick(self).scheduled);
    c.bound("scale", "b", input, "default", "Pending");
    assert(c.pick(self).target_node == "b");
    assert(c.pick(local).target_node == "b");
    assert(c.pick(manifest("", required(peer(driver, "zone"), true))).target_node == "a");
    assert(c.pick(manifest("", required(peer(driver, "zone")))).target_node == "c");
    assert(c.pick(manifest("", preferred(peer(driver), 75))).target_node == "b");
    assert(c.pick(manifest("", preferred(peer(driver, "zone"), 100, true))).target_node == "a");
    assert(c.pick(manifest("", required(peer(driver, "zone", R"(,"mismatchLabelKeys":["revision"])")))).target_node == "c");
    assert(!c.pick(manifest("", required(peer(driver, "zone", R"(,"matchLabelKeys":["revision"])")))).scheduled);
    // Two unrelated Pods cannot jointly satisfy one required conjunction.
    c.bound("alt", "b", R"({"model":"v2"})");
    const auto second = R"({"matchLabels":{"model":"v2"}})";
    auto together = manifest("", required(peer(driver) + "," + peer(second, "zone")));
    assert(!c.pick(together).scheduled);
    c.bound("scale", "b", R"({"role":"driver","model":"v2"})");
    assert(c.pick(together).target_node == "b");
    // A full, cordoned board can still establish the domain.
    c.node("b", "east", R"({"unschedulable":true})");
    assert(!c.pick(local).scheduled);
    assert(c.pick(manifest("", required(peer(driver, "zone")))).target_node == "c");
    c.node("c", "");
    assert(!c.pick(manifest("", required(peer(driver, "zone")))).scheduled);
    c.bound("scale", "b", input, "default", "Succeeded");
    assert(!c.pick(manifest("", required(peer(driver, "zone")))).scheduled);
}

void namespace_and_reverse_placement() {
    Cluster c;
    c.node("a", "west");
    c.node("b", "east");
    c.node("c", "east");
    auto label = [&](const std::string& ns, const std::string& team) {
        const auto doc = R"({"metadata":{"name":")" + ns + R"(","labels":{"team":")" + team + R"("}}})";
        assert(c.store->put("/registry/namespaces/" + ns, doc, true).ok());
    };
    const auto worker = R"({"matchLabels":{"role":"sensor"}})";
    const auto sensor = R"({"role":"sensor"})";
    const auto teams = R"(,"namespaceSelector":{"matchLabels":{"team":"instruments"}})";
    const auto remote = [&](const std::string& extra) {
        return c.pick(manifest("", required(peer(worker, "zone", extra))));
    };
    c.bound("sense", "b", sensor, "lab");
    assert(!remote("").scheduled);
    assert(remote(R"(,"namespaceSelector":{})").target_node == "c");
    assert(remote(R"(,"namespaces":["lab"])").target_node == "c");
    assert(!remote(teams).scheduled);
    label("lab", "instruments");
    assert(remote(teams).target_node == "c");
    assert(remote(R"(,"namespaceSelector":{"matchLabels":{"kubernetes.io/metadata.name":"lab"}})").target_node == "c");
    label("lab", "other");
    assert(!remote(teams).scheduled);
    assert(remote(std::string(teams) + R"(,"namespaces":["lab"])").target_node == "c");

    label("default", "instruments");
    c.bound("guard", "a", sensor, "lab", "Running", false, required(peer(selector, "zone", teams), true));
    c.bound("second", "b", sensor, "default", "Running", false, required(peer(selector, "zone"), true));
    const auto rejected = c.pick(manifest(""));
    assert(!rejected.scheduled && rejected.failure_reason.find("existing pods' anti-affinity") != std::string::npos);
    label("default", "other");
    assert(c.pick(manifest("")).target_node == "a");
    assert(c.pick(manifest("", "", app, "other")).scheduled);
    c.bound("second", "b", sensor, "default", "Failed");
    c.bound("ask", "b", sensor, "default", "Running", false, preferred(peer(selector), 80));
    assert(c.pick(manifest("")).target_node == "b");
}

void peer_validation() {
    for (const auto& rule : {required(peer(selector, "")), required(peer(selector, "zone", R"(,"namespaces":"default")")),
            required(peer(selector, "zone", R"(,"namespaces":["a/b"])")), required(peer(selector, "zone", R"(,"namespaceSelector":false)")),
            required(peer(selector, "zone", R"(,"matchLabelKeys":["revision"],"mismatchLabelKeys":["revision"])")),
            required(peer(selector, "zone", R"(,"mismatchLabelKeys":["app"])"), true),
            required(R"({"topologyKey":"zone","matchLabelKeys":["app"]})"), preferred(peer(selector), 101),
            preferred(peer(selector), 0, true), std::string(R"(,"affinity":{"podAffinity":{"preferredDuringSchedulingIgnoredDuringExecution":[{}]}})")}) {
        const auto doc = parse(manifest("", rule));
        const auto reason = models::validate_pod_placement(*doc.get("spec"));
        assert(reason.find("affinity.pod") == 0);
    }
}

void validation() {
    Cluster c;
    api::RouteHandler api(*c.store, c.scheduler.get());
    auto create = [&](const std::string& rules) {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = api::HttpMethod::Post;
        req.path = "/api/v1/namespaces/default/pods";
        req.body = manifest(rules);
        return api.handle_request(req, arena);
    };
    for (const auto& bad : {rule(""), rule("zone", "BestEffort"), rule() + "," + rule(),
                            rule("zone", "ScheduleAnyway", R"(,"minDomains":1)"),
                            rule("zone", "DoNotSchedule", R"(,"minDomains":1.2)"),
                            rule("zone", "DoNotSchedule", R"(,"nodeTaintsPolicy":"bad")"),
                            rule("zone", "DoNotSchedule", R"(,"matchLabelKeys":["app"])"),
                            rule("zone", "DoNotSchedule", R"(,"mismatchLabelKeys":["revision"])"),
                            rule("zone", "DoNotSchedule", "", R"({"matchExpressions":[{"key":"app","operator":"In","values":[3]}]})"),
                            std::string(R"({"maxSkew":0,"topologyKey":"zone","whenUnsatisfiable":"DoNotSchedule"})")}) {
        const auto response = create(bad);
        assert(response.status_code == 422 && response.body.find("topologySpreadConstraints") != std::string::npos);
    }
    assert(create(rule() + "," + rule("zone", "ScheduleAnyway")).status_code == 201);
}

} // namespace

int main() {
    spread_across_zones();
    domain_inclusion();
    soft_and_revisions();
    preview_move();
    peer_placement();
    namespace_and_reverse_placement();
    peer_validation();
    validation();
    std::cout << "Topology placement tests passed" << std::endl;
}
