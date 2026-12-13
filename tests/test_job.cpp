// batch/v1 with explicit uptime and wall clocks, including control-plane reboot.
#include "api/route_handler.hpp"
#include "controller/workload_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/job.hpp"
#include "kubelet/pod_env.hpp"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <set>

using namespace kube32;
using api::HttpMethod;
using models::JsonValue;

namespace {
const std::string jobs = "/apis/batch/v1/namespaces/default/jobs";
const std::string job = jobs + "/sensor";
const std::string prefix = "/registry/pods/default/";
constexpr uint64_t kWall = 1800000000000ULL;

JsonValue parse(const std::string& json) {
    std::string err;
    JsonValue doc;
    assert(models::parse_json(json, doc, err));
    return doc;
}

std::unique_ptr<storage::Store> ram() {
    storage::StoreOptions o;
    o.enable_flash_persistence = false;
    return storage::create_radix_store(o);
}

bool condition(const JsonValue& status, const std::string& type, const std::string& reason = "") {
    if (const auto* list = status.get("conditions"))
        for (const auto& c : list->items())
            if (c.get_string("type") == type && c.get_string("status") == "True" &&
                (reason.empty() || c.get_string("reason") == reason)) return true;
    return false;
}

struct Cluster {
    std::unique_ptr<storage::Store> store{ram()};
    api::RouteHandler api{*store};
    controller::WorkloadController controller{*store};

    api::HttpResponse call(HttpMethod method, const std::string& url, const std::string& json = "") {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(url, req.path, req.query_string);
        req.content_type = "application/merge-patch+json";
        req.body = json;
        return api.handle_request(req, arena);
    }
    int add(const std::string& fields = "", const std::string& policy = "Never", const std::string& query = "") {
        return call(HttpMethod::Post, jobs + query,
            R"({"metadata":{"name":"sensor","uid":"client","generation":99},"status":{"succeeded":100},"spec":{)" +
            (fields.empty() ? "" : fields + ",") +
            R"("template":{"spec":{"restartPolicy":")" + policy +
            R"(","containers":[{"name":"read","image":"wasm://embedded/echo:v1"}]}}}})").status_code;
    }
    int patch(const std::string& fields) {
        return call(HttpMethod::Patch, job, R"({"spec":{)" + fields + "}}").status_code;
    }
    JsonValue get() {
        const auto res = call(HttpMethod::Get, job);
        assert(res.status_code == 200);
        return parse(res.body);
    }
    JsonValue status() {
        auto j = get();
        assert(j.get("status"));
        return *j.get("status");
    }
    std::vector<JsonValue> pods(const std::string& phase = "") {
        std::vector<JsonValue> result;
        auto read = store->visit(prefix, [&](const std::string&, const std::string& body) {
            auto p = parse(body);
            if (phase.empty() || p.get("status")->get_string("phase") == phase) result.push_back(std::move(p));
            return true;
        });
        assert(read.ok());
        return result;
    }
    static std::string key(const JsonValue& p) { return prefix + p.get("metadata")->get_string("name"); }
    static int index(const JsonValue& p) {
        return std::stoi(p.get("metadata")->get("annotations")->get_string(models::kJobIndex));
    }
    JsonValue pending(int i) {
        for (const auto& p : pods("Pending")) if (index(p) == i) return p;
        assert(false);
        return {};
    }
    void phase(JsonValue p, const std::string& value, bool bound = false, int restarts = 0) {
        p.set("status", parse(R"({"phase":")" + value + R"(","containerStatuses":[{"restartCount":)" + std::to_string(restarts) + "}]}"));
        if (bound) p.get_mut("spec")->set("nodeName", parse(R"("board")"));
        assert(store->put(key(p), p.to_string(), true).ok());
    }
    void tick(uint64_t ms, uint64_t wall = 0) { controller.reconcile_at(ms, wall); }
};

void admission() {
    Cluster c;
    for (const auto* fields : {
        R"("completionMode":"Indexed")", R"("completionMode":"First")", R"("completionMode":1)",
        R"("parallelism":-1)", R"("completions":1.5)", R"("suspend":"true")", R"("backoffLimit":-1)",
        R"("ttlSecondsAfterFinished":2147483648)", R"("activeDeadlineSeconds":0)", R"("activeDeadlineSeconds":-1)",
        R"("activeDeadlineSeconds":0.5)", R"("backoffLimitPerIndex":1)", R"("maxFailedIndexes":1)",
        R"("manualSelector":true)", R"("managedBy":"other")", R"("successPolicy":{})",
        R"("completionMode":"Indexed","parallelism":100001,"completions":2)",
        R"("completionMode":"Indexed","backoffLimitPerIndex":0,"maxFailedIndexes":3,"completions":2)"}) {
        assert(c.add(fields) == 422);
    }
    assert(c.add(R"("completionMode":"Indexed","completions":4,"backoffLimitPerIndex":1)", "OnFailure") == 422);
    assert(c.add("", "Never", "?dryRun=All") == 201);
    assert(c.call(HttpMethod::Get, job).status_code == 404);
    assert(c.add() == 201);
    auto doc = c.get();
    const auto uid = doc.get("metadata")->get_string("uid");
    assert(uid != "client" && doc.get("metadata")->get_int("generation") == 1 && !doc.get("status"));
    assert(doc.get("spec")->get("selector")->get("matchLabels")->get_string("batch.kubernetes.io/controller-uid") == uid);
    assert(c.patch(R"("parallelism":2)") == 200);
    assert(c.patch(R"("completionMode":"Indexed")") == 422);
    assert(c.patch(R"("completions":4)") == 422);
    assert(c.patch(R"("template":{"spec":{"restartPolicy":"Always"}})") == 422);
    assert(c.patch(R"("template":{"spec":{"restartPolicy":"OnFailure"}})") == 422);
    assert(c.patch(R"("activeDeadlineSeconds":"1")") == 422);
    assert(c.call(HttpMethod::Put, job, doc.to_string()).status_code == 409);
    assert(c.call(HttpMethod::Patch, job, R"({"metadata":{"uid":"wrong"}})").status_code == 409);
    assert(c.call(HttpMethod::Patch, job, R"({"metadata":{"namespace":"other"}})").status_code == 422);
    c.tick(1);
    assert(c.pods().size() == 1); // default completions survives a parallelism change
    assert(parse(c.call(HttpMethod::Get, job + "/status").body).get("status")->get_int("active") == 1);
    assert(c.call(HttpMethod::Delete, job + "/status").status_code == 405);
    assert(c.call(HttpMethod::Patch, job + "/status", R"({"status":{"succeeded":99}})").status_code == 405);
    assert(c.call(HttpMethod::Patch, job, R"({"status":{"succeeded":99}})").status_code == 200);
    assert(c.status().get_int("succeeded", -1) == 0);
    doc = c.get();
    auto* spec = doc.get_mut("spec")->get_mut("template")->get_mut("spec");
    std::reverse(spec->mutable_members().begin(), spec->mutable_members().end());
    assert(c.call(HttpMethod::Put, job, doc.to_string()).status_code == 200);
}

void indexed() {
    Cluster c;
    assert(c.add(R"("completions":5,"parallelism":2,"completionMode":"Indexed","suspend":true)") == 201);
    c.tick(0, kWall);
    assert(c.pods().empty() && condition(c.status(), "Suspended") && !c.status().get("startTime"));
    assert(c.patch(R"("suspend":false)") == 200);
    c.tick(1000, kWall + 1000);
    assert(c.status().get_int("active") == 2);
    const auto uid = c.get().get("metadata")->get_string("uid");
    for (const auto& p : c.pods()) {
        const auto i = std::to_string(Cluster::index(p));
        const auto* labels = p.get("metadata")->get("labels");
        assert(labels->get_string(models::kJobIndex) == i && labels->get_string("batch.kubernetes.io/controller-uid") == uid);
        assert(p.get("spec")->get_string("hostname") == "sensor-" + i);
        kubelet::PodEnvContext ctx;
        std::vector<std::pair<std::string, std::string>> env;
        std::string why;
        assert(kubelet::build_container_env(p.to_string(), ctx, env, why));
        assert(std::find(env.begin(), env.end(), std::make_pair(std::string("HOSTNAME"), "sensor-" + i)) != env.end());
        assert(std::find(env.begin(), env.end(), std::make_pair(std::string("JOB_COMPLETION_INDEX"), i)) != env.end());
    }
    // A duplicate success never satisfies a second index.
    auto second = c.pending(1);
    c.phase(second, "Succeeded");
    second.get_mut("metadata")->set("name", parse(R"("duplicate")"));
    c.phase(second, "Succeeded");
    c.tick(2000, kWall + 2000);
    assert(c.status().get_int("succeeded") == 1 && c.status().get_string("completedIndexes") == "1");
    c.phase(c.pending(2), "Succeeded");
    c.tick(3000, kWall + 3000);
    assert(c.status().get_string("completedIndexes") == "1,2");
    assert(c.patch(R"("suspend":true)") == 200);
    c.tick(5000, kWall + 5000);
    assert(c.pods("Pending").empty() && !c.status().get("startTime"));
    for (const auto& p : c.pods()) assert(c.store->remove(Cluster::key(p)).ok());
    assert(c.patch(R"("suspend":false)") == 200);
    controller::WorkloadController reboot(*c.store);
    reboot.reconcile_at(0, kWall + 100000);
    assert(!condition(c.status(), "Suspended") && c.status().get_string("startTime") == models::format_rfc3339(kWall + 100000));
    assert(c.pods().size() == 2 && c.status().get_string("completedIndexes") == "1,2");
    c.phase(c.pending(0), "Succeeded");
    c.phase(c.pending(3), "Succeeded");
    reboot.reconcile_at(1000, kWall + 101000);
    assert(c.status().get_string("completedIndexes") == "0-3");
    c.phase(c.pending(4), "Succeeded");
    reboot.reconcile_at(2000, kWall + 102000);
    assert(condition(c.status(), "Complete") && c.status().get_string("completedIndexes") == "0-4");
    assert(c.status().get_int("succeeded") == 5);
    const auto version = c.get().get("metadata")->get_string("resourceVersion");
    reboot.reconcile_at(3000, kWall + 103000);
    assert(c.get().get("metadata")->get_string("resourceVersion") == version);
}

void deadline_and_cleanup() {
    Cluster c;
    assert(c.add(R"("activeDeadlineSeconds":4,"ttlSecondsAfterFinished":2)") == 201);
    c.tick(0);
    assert(c.patch(R"("suspend":true)") == 200);
    c.tick(3000);
    c.tick(9000);
    assert(c.pods().empty() && !condition(c.status(), "Failed"));
    assert(c.patch(R"("suspend":false)") == 200);
    c.tick(10000);
    c.tick(13999);
    assert(c.pods().size() == 1 && !condition(c.status(), "Failed"));
    c.tick(14000);
    assert(c.pods().empty() && condition(c.status(), "Failed", "DeadlineExceeded"));
    c.tick(15999);
    assert(c.call(HttpMethod::Get, job).status_code == 200);
    c.tick(16000);
    assert(c.call(HttpMethod::Get, job).status_code == 404);

    assert(c.add(R"("activeDeadlineSeconds":5,"ttlSecondsAfterFinished":10)") == 201);
    c.tick(17000, kWall);
    auto pod = c.pods().front();
    c.phase(pod, "Running", true);
    controller::WorkloadController restart(*c.store);
    restart.reconcile_at(0, kWall + 6000);
    assert(condition(c.status(), "FailureTarget", "DeadlineExceeded") && !condition(c.status(), "Failed"));
    assert(c.status().get_int("terminating") == 1 && c.pods()[0].get("metadata")->get("deletionTimestamp"));
    assert(c.store->remove(Cluster::key(pod)).ok());
    restart.reconcile_at(1000, kWall + 7000);
    assert(condition(c.status(), "Failed"));
    controller::WorkloadController reset(*c.store);
    reset.reconcile_at(1, kWall + 16000);
    assert(c.call(HttpMethod::Get, job).status_code == 200);
    // A later wall-clock correction cannot extend the elapsed TTL.
    reset.reconcile_at(1001, kWall);
    assert(c.call(HttpMethod::Get, job).status_code == 404);
}

void external_cleanup() {
    Cluster c;
    assert(c.add(R"("ttlSecondsAfterFinished":0)") == 201);
    const std::string hold = R"({"metadata":{"finalizers":["lab.example/archive"]}})";
    const std::string release = R"({"metadata":{"finalizers":[]}})";
    assert(c.call(HttpMethod::Patch, job, hold).status_code == 200);
    c.tick(0);
    auto p = c.pods().front();
    const auto url = "/api/v1/namespaces/default/pods/" + p.get("metadata")->get_string("name");
    assert(c.call(HttpMethod::Patch, url, hold).status_code == 422);
    assert(c.call(HttpMethod::Patch, url, R"({"metadata":{"ownerReferences":[{"uid":"wrong","kind":"Job","controller":true}]}})").status_code == 422);
    assert(c.call(HttpMethod::Patch, url,
        R"({"metadata":{"finalizers":["batch.kubernetes.io/job-tracking","lab.example/archive"]}})").status_code == 200);
    c.phase(c.pods().front(), "Succeeded");
    assert(c.call(HttpMethod::Delete, url).status_code == 202);
    assert(c.call(HttpMethod::Patch, url, release).status_code == 422);
    c.tick(1);
    c.tick(2);
    c.tick(3);
    auto terminal = c.pods("Succeeded");
    assert(terminal.size() == 1 && !models::job_tracking(*terminal[0].get("metadata")));
    assert(terminal[0].get("metadata")->get("finalizers")->items().at(0).string() == "lab.example/archive");
    assert(models::deleting(c.get().get("metadata")) && c.status().get_int("succeeded") == 1);
    assert(c.call(HttpMethod::Patch, job, release).status_code == 200);
    c.tick(4);
    assert(c.pods().size() == 1);
    assert(c.call(HttpMethod::Patch, url, release).status_code == 200);
    assert(c.pods().empty() && c.call(HttpMethod::Get, job).status_code == 404);
}

void result_tracking() {
    Cluster c;
    assert(c.add(R"("completions":3,"parallelism":1,"backoffLimit":1)") == 201);
    c.tick(0);
    auto first = c.pods().front();
    const auto url = "/api/v1/namespaces/default/pods/" + first.get("metadata")->get_string("name");
    c.phase(first, "Succeeded");
    // A client collecting old Pods races the controller, even with grace=0.
    assert(c.call(HttpMethod::Delete, url + "?gracePeriodSeconds=0").status_code == 200);
    assert(c.pods("Succeeded").size() == 1);
    c.tick(1);
    assert(c.status().get_int("succeeded") == 1 && c.pods("Succeeded").empty());
    auto next = c.pods("Pending").front();
    c.phase(next, "Failed");
    c.tick(2);
    assert(c.status().get_int("failed") == 1);
    assert(c.store->remove(Cluster::key(next)).ok());
    controller::WorkloadController reboot(*c.store);
    reboot.reconcile_at(0, 0);
    reboot.reconcile_at(10000, 0);
    assert(c.status().get_int("failed") == 1 && c.status().get_int("succeeded") == 1);
    assert(c.pods("Pending").size() == 1);
    c.phase(c.pods("Pending").front(), "Failed");
    reboot.reconcile_at(10001, 0);
    assert(condition(c.status(), "Failed", "BackoffLimitExceeded"));
    assert(c.status().get_int("failed") == 2);

    // A restart after recording a UID but before or after removing the
    // finalizer converges to the same count, exactly once.
    for (bool gone : {false, true}) {
        Cluster r;
        assert(r.add(R"("completions":2)") == 201);
        r.tick(0);
        auto p = r.pods().front();
        r.phase(p, "Succeeded");
        auto doc = r.get();
        const auto uid = p.get("metadata")->get_string("uid");
        doc.get_mut("status")->set("uncountedTerminatedPods", parse(R"({"succeeded":[")" + uid + R"("]})"));
        assert(r.store->put("/registry/jobs/default/sensor", doc.to_string(), true).ok());
        if (gone) assert(r.store->remove(Cluster::key(p)).ok());
        controller::WorkloadController recovered(*r.store);
        recovered.reconcile_at(1, 0);
        recovered.reconcile_at(2, 0);
        assert(r.status().get_int("succeeded") == 1 && r.status().get_int("active") == 1);
        assert(r.status().get("uncountedTerminatedPods")->members().empty());
        assert(r.pods("Pending").size() == 1);
        r.phase(r.pods("Pending").front(), "Succeeded");
        recovered.reconcile_at(3, 0);
        assert(condition(r.status(), "Complete") && r.status().get_int("succeeded") == 2);
    }
}

void result_burst() {
    // During a power cut the last Pod in storage order was staged. More
    // results than fit in one controller pass arrive before recovery.
    Cluster c;
    assert(c.add(R"("completions":33,"parallelism":33)") == 201);
    for (int i = 0; i < 5; ++i) c.tick(i);
    auto group = c.pods();
    assert(group.size() == 33);
    for (const auto& p : group) c.phase(p, "Succeeded");
    const auto uid = group.back().get("metadata")->get_string("uid");
    auto doc = c.get();
    doc.get_mut("status")->set("uncountedTerminatedPods", parse(R"({"succeeded":[")" + uid + R"("]})"));
    assert(c.store->put("/registry/jobs/default/sensor", doc.to_string(), true).ok());
    controller::WorkloadController recovered(*c.store);
    for (int i = 0; i < 5; ++i) recovered.reconcile_at(i, 0);
    assert(condition(c.status(), "Complete") && c.status().get_int("succeeded") == 33);
    assert(c.status().get("uncountedTerminatedPods")->members().empty());
    for (const auto& p : c.pods()) assert(!models::job_tracking(*p.get("metadata")));
}

void retry_after_cleanup() {
    Cluster c;
    assert(c.add(R"("completions":1,"completionMode":"Indexed","backoffLimitPerIndex":1)") == 201);
    c.tick(0);
    auto p = c.pending(0);
    c.phase(p, "Failed");
    const auto url = "/api/v1/namespaces/default/pods/" + p.get("metadata")->get_string("name");
    assert(c.call(HttpMethod::Delete, url).status_code == 200);
    c.tick(1000);
    assert(c.pods().empty() && c.status().get_int("failed") == 1);
    assert(c.call(HttpMethod::Patch, job, R"({"metadata":{"annotations":null}})").status_code == 200);
    controller::WorkloadController reboot(*c.store);
    reboot.reconcile_at(0, 0);
    reboot.reconcile_at(9999, 0);
    assert(c.pods().empty());
    reboot.reconcile_at(10000, 0);
    auto retry = c.pending(0);
    assert(retry.get("metadata")->get("annotations")->get_string(models::kJobFailures) == "1");
    c.phase(retry, "Failed");
    reboot.reconcile_at(11000, 0);
    assert(condition(c.status(), "Failed", "FailedIndexes") && c.status().get_int("failed") == 2);
}

void retries() {
    Cluster c;
    assert(c.add(R"("completions":4,"parallelism":1,"completionMode":"Indexed","backoffLimitPerIndex":1)") == 201);
    c.tick(0);
    c.phase(c.pending(0), "Failed");
    c.tick(1000);
    c.phase(c.pending(1), "Succeeded");
    c.tick(2000);
    c.phase(c.pending(2), "Succeeded");
    c.tick(3000);
    c.phase(c.pending(3), "Succeeded");
    c.tick(10999);
    assert(c.pods("Pending").empty() && !condition(c.status(), "Complete"));
    c.tick(11000);
    auto retry = c.pending(0);
    assert(retry.get("metadata")->get("annotations")->get_string(models::kJobFailures) == "1");
    c.phase(retry, "Failed");
    c.tick(12000);
    assert(condition(c.status(), "Failed", "FailedIndexes"));
    assert(c.status().get_string("failedIndexes") == "0" && c.status().get_string("completedIndexes") == "1-3");

    Cluster stop;
    assert(stop.add(R"("completions":3,"parallelism":2,"completionMode":"Indexed","backoffLimitPerIndex":0,"maxFailedIndexes":0)") == 201);
    stop.tick(0);
    stop.phase(stop.pending(1), "Failed");
    stop.tick(1);
    assert(stop.pods("Pending").empty() && condition(stop.status(), "Failed", "MaxFailedIndexesExceeded"));

    Cluster restart;
    assert(restart.add(R"("backoffLimit":2)", "OnFailure") == 201);
    restart.tick(0);
    auto p = restart.pods().front();
    restart.phase(p, "Running", false, 1);
    restart.tick(1);
    assert(!condition(restart.status(), "Failed"));
    restart.phase(p, "Running", false, 2);
    restart.tick(2);
    assert(condition(restart.status(), "Failed", "BackoffLimitExceeded"));
}

void queues_and_limits() {
    Cluster c;
    assert(c.add(R"("parallelism":3,"ttlSecondsAfterFinished":0)") == 201);
    c.tick(0);
    auto group = c.pods();
    assert(group.size() == 3);
    c.phase(group.front(), "Succeeded");
    c.tick(1);
    assert(c.status().get_int("active") == 2 && !condition(c.status(), "Complete"));
    c.phase(group[1], "Succeeded");
    c.phase(group[2], "Succeeded");
    c.tick(2);
    assert(condition(c.status(), "Complete"));
    c.tick(3);
    assert(c.pods().empty() && c.call(HttpMethod::Get, job).status_code == 404);

    assert(c.add(R"("completions":2147483647,"parallelism":100000,"completionMode":"Indexed")") == 201);
    c.tick(10);
    assert(c.pods().size() == 8);
    assert(c.patch(R"("parallelism":0)") == 200);
    c.tick(20);
    assert(c.pods().empty() && !condition(c.status(), "Complete"));
    assert(c.patch(R"("parallelism":1)") == 200);
    c.tick(30);
    assert(c.pods().size() == 1 && Cluster::index(c.pods()[0]) == 0);
    auto doc = c.get();
    doc.get_mut("status")->set("completedIndexes", parse(R"("0-2147483645")"));
    assert(c.store->put("/registry/jobs/default/sensor", doc.to_string(), true).ok());
    c.tick(40);
    assert(c.pods().size() == 1 && Cluster::index(c.pods()[0]) == 2147483646);
    c.phase(c.pods()[0], "Succeeded");
    c.tick(50);
    assert(condition(c.status(), "Complete") && c.status().get_string("completedIndexes") == "0-2147483646");
}

} // namespace

int main() {
    admission();
    indexed();
    deadline_and_cleanup();
    result_tracking();
    external_cleanup();
    result_burst();
    retry_after_cleanup();
    retries();
    queues_and_limits();
    std::cout << "Job admission, indexed work, retries, deadlines, suspension and cleanup passed\n";
}
