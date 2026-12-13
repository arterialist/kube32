// Cleanup controllers and workers can finish in either order, including
// across flash recovery, node reassignment and same-name recreation.
#include "api_test_cluster.hpp"
#include "controller/deployment_controller.hpp"
#include "controller/finalization.hpp"
#include "models/availability.hpp"

using namespace kube32;
using namespace kube32::test;

namespace {
const std::string ns = "/api/v1/namespaces/default/";
const std::string maps = ns + "configmaps";
const std::string map = maps + "/sample";
const std::string pods = ns + "pods";
const std::string app = pods + "/reader";
const std::string release = R"({"metadata":{"finalizers":[]}})";
const std::string create = R"({"metadata":{"name":"sample","finalizers":["lab.example/archive","lab.example/audit"]}})";
const std::string reader = R"({"metadata":{"name":"reader","finalizers":["lab.example/archive"]},)"
                           R"("spec":{"nodeName":"board-a","containers":[{"name":"read","image":"embedded/echo"}]}})";

void persisted_cleanup() {
    storage::RamFlashRegion flash(64 * 4096);
    std::string uid;
    {
        Cluster c(&flash);
        for (const char* bad : {"true", "1", R"(["bare"])", R"([".org/test"])", R"(["org/too/many"])",
                                R"(["foo.example/f-"])", R"(["bad_domain/x"])", R"(["org/a","org/a"])", R"([null])"}) {
            assert(c.call(HttpMethod::Post, maps, std::string(R"({"metadata":{"name":"bad","finalizers":)") +
                          bad + "}}").status_code == 422);
        }
        auto initial = c.ok(HttpMethod::Post, maps, create);
        uid = initial.get("metadata")->get_string("uid");
        const auto before = c.store->current_version();
        assert(c.call(HttpMethod::Delete, map + "?dryRun=All").status_code == 202);
        assert(!models::deleting(c.ok(HttpMethod::Get, map).get("metadata")) && c.store->current_version() == before);
        assert(c.call(HttpMethod::Delete, map).status_code == 202);
        const auto started = c.store->current_version();
        assert(c.call(HttpMethod::Delete, map).status_code == 202 && c.store->current_version() == started);
        assert(c.call(HttpMethod::Post, maps, create).status_code == 409);
        assert(c.call(HttpMethod::Patch, map, R"({"metadata":{"finalizers":["org/new"]}})").status_code == 422);
        c.ok(HttpMethod::Patch, map, R"({"metadata":{"finalizers":["lab.example/audit"]}})");
        assert(c.call(HttpMethod::Put, map, create).status_code == 422);
        assert(c.store->commit().ok());
    }
    {
        Cluster c(&flash);
        auto current = c.ok(HttpMethod::Get, map);
        const auto* meta = current.get("metadata");
        assert(models::deleting(meta) && meta->get_string("uid") == uid);
        assert(models::has_finalizer(meta, "lab.example/audit") && !models::has_finalizer(meta, "lab.example/archive"));
        assert(c.call(HttpMethod::Patch, map, R"({"metadata":{"resourceVersion":"1","finalizers":[]}})").status_code == 409);
        const auto version = c.store->current_version();
        auto preview = c.ok(HttpMethod::Patch, map + "?dryRun=All", release);
        assert(!models::has_finalizers(preview.get("metadata")) && c.store->current_version() == version);
        int deleted = 0;
        auto handle = c.store->watch("/registry/configmaps/default/", [&](const storage::WatchEvent& ev) {
            assert(ev.type == storage::WatchEventType::Deleted);
            ++deleted;
        });
        current.get_mut("metadata")->remove("finalizers");
        c.ok(HttpMethod::Put, map, current.to_string());
        c.store->unwatch(handle);
        assert(deleted == 1 && c.call(HttpMethod::Get, map).status_code == 404);
        assert(c.store->commit().ok());
    }
    Cluster c(&flash);
    assert(c.call(HttpMethod::Get, map).status_code == 404);
    assert(c.ok(HttpMethod::Post, maps, create).get("metadata")->get_string("uid") != uid);
    assert(c.call(HttpMethod::Patch, map, R"({"metadata":{"uid":")" + uid + R"(","finalizers":[]}})").status_code == 409);
}

void worker_acknowledgment() {
    Cluster c;
    auto pod = c.ok(HttpMethod::Post, pods, reader);
    assert(c.call(HttpMethod::Patch, app,
        R"({"metadata":{"finalizers":["batch.kubernetes.io/job-tracking"]}})").status_code == 422);
    const auto uid = pod.get("metadata")->get_string("uid");
    const auto ack = R"({"gracePeriodSeconds":0,"preconditions":{"uid":")" + uid + R"("}})";
    const auto a = app + "?nodeName=board-a", b = app + "?nodeName=board-b";
    assert(c.call(HttpMethod::Delete, a, ack).status_code == 409);
    const auto running = R"({"status":{"phase":"Running","conditions":[{"type":"Ready","status":"True"}]}})";
    c.ok(HttpMethod::Patch, app + "/status", running);
    assert(c.call(HttpMethod::Delete, app).status_code == 202);
    assert(c.call(HttpMethod::Delete, app + "?gracePeriodSeconds=0").status_code == 202);
    assert(c.call(HttpMethod::Delete, a + "&gracePeriodSeconds=0").status_code == 422);
    assert(c.call(HttpMethod::Patch, app, R"({"spec":{"nodeName":""},"metadata":{"finalizers":[]}})").status_code == 422);
    // Recreate the state seen by a late ack after node recovery moved a
    // task. The Pod UID alone does not identify the assigned worker.
    const std::string key = "/registry/pods/default/reader";
    std::string raw;
    uint64_t version = 0;
    assert(c.store->get_extended(key, raw, &version).ok());
    pod = parse(raw);
    pod.get_mut("spec")->get_mut("nodeName")->mutable_string() = "board-b";
    assert(c.store->put_extended(key, pod.to_string(), true, true, version).ok());
    assert(c.call(HttpMethod::Delete, a, ack).status_code == 409);
    assert(c.ok(HttpMethod::Get, app).get("status")->get_string("phase") == "Running");
    assert(c.call(HttpMethod::Delete, b, ack).status_code == 202);
    pod = c.ok(HttpMethod::Get, app);
    assert(models::pod_stopped(pod) && !models::pod_ready_condition(pod));
    assert(pod.get("status")->get_string("reason") == "Terminated");
    version = c.store->current_version();
    assert(c.call(HttpMethod::Delete, b, ack).status_code == 202 && c.store->current_version() == version);
    assert(c.call(HttpMethod::Patch, app + "/status", running).status_code == 409);
    c.ok(HttpMethod::Patch, app, release);
    assert(!c.present(key));

    // Cleanup may finish before the board reconnects. It still needs to
    // stop its task, and an earlier incarnation cannot acknowledge it.
    pod = c.ok(HttpMethod::Post, pods, reader);
    const auto second = pod.get("metadata")->get_string("uid");
    assert(second != uid && c.call(HttpMethod::Delete, app).status_code == 202);
    c.ok(HttpMethod::Patch, app, release);
    assert(c.call(HttpMethod::Delete, a, ack).status_code == 409 && c.present(key));
    c.ok(HttpMethod::Delete, a, R"({"gracePeriodSeconds":0,"preconditions":{"uid":")" + second + R"("}})");
    assert(!c.present(key));
}

void ownership() {
    Cluster c;
    controller::DeploymentController deployments(*c.store);
    const std::string path = "/apis/apps/v1/namespaces/default/deployments";
    const std::string name = path + "/sensors";
    c.ok(HttpMethod::Post, path, R"({
        "metadata":{"name":"sensors","finalizers":["lab.example/drain"]},
        "spec":{"replicas":1,"strategy":{"type":"Recreate"},"selector":{"matchLabels":{"app":"sensors"}},
          "template":{"metadata":{"labels":{"app":"sensors"},"finalizers":["lab.example/archive"]},
          "spec":{"containers":[{"name":"reader","image":"embedded/echo"}]}}}})");
    deployments.reconcile_at(1);
    auto items = c.ok(HttpMethod::Get, pods).get("items")->items();
    assert(items.size() == 1);
    const auto child = pods + "/" + items[0].get("metadata")->get_string("name");
    // An unbound Pod retained for cleanup occupies no hardware. Even
    // Recreate can launch its replacement while the record is visible.
    assert(c.call(HttpMethod::Delete, child).status_code == 202);
    deployments.reconcile_at(2);
    assert(c.count("/registry/pods/") == 2);
    c.ok(HttpMethod::Patch, child, release);
    items = c.ok(HttpMethod::Get, pods).get("items")->items();
    assert(items.size() == 1);
    const auto next = pods + "/" + items[0].get("metadata")->get_string("name");
    assert(c.call(HttpMethod::Delete, name + "/status").status_code == 405);
    assert(c.call(HttpMethod::Delete, name).status_code == 202);
    c.ok(HttpMethod::Patch, name, R"({"spec":{"replicas":2}})");
    deployments.reconcile_at(3);
    assert(c.count("/registry/pods/") == 1 && !models::deleting(c.ok(HttpMethod::Get, next).get("metadata")));
    c.ok(HttpMethod::Patch, name, release);
    deployments.reconcile_at(4);
    assert(models::deleting(c.ok(HttpMethod::Get, next).get("metadata")));
    c.ok(HttpMethod::Patch, next, release);
    assert(c.count("/registry/pods/") == 0);

    const std::string nodes = "/api/v1/nodes", board = nodes + "/sample";
    c.ok(HttpMethod::Post, nodes, create);
    assert(c.call(HttpMethod::Delete, board + "/status").status_code == 405);
    assert(c.call(HttpMethod::Delete, board, R"({"preconditions":{"uid":"other"}})").status_code == 409);
    assert(c.call(HttpMethod::Delete, board).status_code == 202);
    assert(c.call(HttpMethod::Patch, board, R"({"metadata":{"deletionGracePeriodSeconds":99}})").status_code == 422);
    c.ok(HttpMethod::Patch, board, release);
    assert(c.call(HttpMethod::Get, board).status_code == 404);
}
} // namespace

int main() {
    persisted_cleanup();
    worker_acknowledgment();
    ownership();
    std::cout << "Finalizer lifecycle passed\n";
}
