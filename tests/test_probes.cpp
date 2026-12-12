#include "api/route_handler.hpp"
#include "kubelet/probes.hpp"
#include "mem/monotonic_arena.hpp"
#include "runtime/app_pod.hpp"

#include <cassert>
#include <iostream>

using namespace kube32;
using models::ProbeKind;
using runtime::ProbeRequest;
using kubelet::ContainerProbes;
using api::HttpMethod;

namespace {

std::string spec(const std::string& checks) {
    return R"({"containers":[{"name":"main","image":"wasm://embedded/echo:v1",
        "ports":[{"name":"web","containerPort":8080},{"name":"udp","containerPort":9999,"protocol":"UDP"}],)" + checks + "}]}";
}

std::shared_ptr<const models::ProbePlan> plan(const std::string& checks) {
    models::JsonValue doc;
    std::string err;
    assert(models::parse_json(spec(checks), doc, err));
    std::shared_ptr<const models::ProbePlan> result;
    assert(models::parse_probes(doc, result).empty());
    return result;
}

void admission() {
    storage::StoreOptions opts;
    opts.enable_flash_persistence = false;
    auto store = storage::create_radix_store(opts);
    api::RouteHandler api(*store);
    auto call = [&](HttpMethod method, const std::string& uri, const std::string& body) {
        mem::MonotonicArena arena;
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(uri, req.path, req.query_string);
        req.content_type = "application/strategic-merge-patch+json";
        req.body = body;
        return api.handle_request(req, arena);
    };
    const std::string pods = "/api/v1/namespaces/default/pods";
    const std::string prefix = R"({"metadata":{"name":"sensor"},"spec":)";
    for (const auto* field : {
        R"("livenessProbe":{"exec":{"command":["ls"]}})", R"("readinessProbe":{"tcpSocket":{"port":8080}})",
        R"("startupProbe":{"httpGet":{"port":8080},"successThreshold":2})",
        R"("livenessProbe":{"httpGet":{"port":8080},"failureThreshold":0})",
        R"("readinessProbe":{"httpGet":{"port":8080},"initialDelaySeconds":-1})",
        R"("readinessProbe":{"httpGet":{"port":8080},"timeoutSeconds":1.1})",
        R"("readinessProbe":{"httpGet":{"port":8080},"periodSeconds":"2"})",
        R"("readinessProbe":{"httpGet":{"port":8080},"successThreshold":2147483648})",
        R"("readinessProbe":{"httpGet":{"port":"missing"}})", R"("readinessProbe":{"httpGet":{"port":"udp"}})",
        R"("readinessProbe":{"httpGet":{"port":0}})", R"("readinessProbe":{"httpGet":{"port":70000}})",
        R"("readinessProbe":{"httpGet":{"port":"web","scheme":"HTTPS"}})",
        R"("readinessProbe":{"httpGet":{"port":8080,"path":"http://host/"}})",
        R"("readinessProbe":{"httpGet":{"port":"web","path":"/ok\nBad"}})",
        R"("readinessProbe":{"httpGet":{"port":"web","host":"example.org"}})",
        R"("readinessProbe":{"httpGet":{"port":"web","httpHeaders":[{"name":"a","value":"b"}]}})"}) {
        assert(call(HttpMethod::Post, pods, prefix + spec(field) + "}").status_code == 422);
    }
    const std::string valid = R"("readinessProbe":{"httpGet":{"port":"web"}})";
    assert(call(HttpMethod::Post, pods, prefix + spec(valid) + "}").status_code == 201);
    auto patch = [&](const std::string& field) {
        return call(HttpMethod::Patch, pods + "/sensor", R"({"spec":{"containers":[{"name":"main",)" + field + "}]}}").status_code;
    };
    assert(patch(R"("readinessProbe":{"httpGet":{"path":"/"},"periodSeconds":10})") == 200);
    assert(patch(R"("readinessProbe":{"periodSeconds":1})") == 422);
    assert(patch(R"("readinessProbe":null)") == 422);
    const auto p = plan(valid);
    const auto& r = (*p)[ProbeKind::Readiness];
    assert(r.port == 8080 && r.path == "/" && r.successes == 1 && r.failures == 3 && r.timeout == 1 && r.period == 10);
    assert(!models::parse_pod_manifest(R"({"spec":{"containers":[{"name":"pod"}]}})").probes);
}

ContainerProbes::Update response(ContainerProbes& p, const char* path, uint64_t time, int code) {
    auto call = p.start_due(time);
    assert(call && call->path == path);
    call->finish(code);
    return p.observe(time, false);
}

void startup_and_readiness() {
    ContainerProbes p(plan(R"(
        "startupProbe":{"httpGet":{"port":"web","path":"/boot"},"periodSeconds":1,"initialDelaySeconds":1},
        "readinessProbe":{"httpGet":{"port":8080,"path":"/ready"},"initialDelaySeconds":2,
                          "failureThreshold":2,"successThreshold":2,"periodSeconds":1},
        "livenessProbe":{"httpGet":{"port":"web","path":"/live"},"initialDelaySeconds":12})"), 5);
    assert(!p.ready() && !p.started() && !p.start_due(1004));
    assert(response(p, "/boot", 1005, 400).warning);
    assert(!p.start_due(2004) && !p.started());
    assert(response(p, "/boot", 2005, 302).changed && p.started() && !p.ready());
    assert(!p.start_due(4004)); // readiness delay began after startup
    assert(!response(p, "/ready", 4005, 204).changed && !p.ready());
    assert(response(p, "/ready", 5005, 503).warning && !p.ready());
    response(p, "/ready", 6005, 200);
    assert(response(p, "/ready", 7005, 399).changed && p.ready());
    assert(response(p, "/ready", 8005, 199).warning && p.ready());
    assert(!response(p, "/ready", 9005, 200).changed && p.ready());
    response(p, "/ready", 10005, 500);
    const auto failed = response(p, "/ready", 11005, 503);
    assert(!failed.stop && failed.changed && !failed.warning && !p.ready());
    response(p, "/ready", 12005, 204);
    response(p, "/ready", 13005, 204);
    assert(p.ready() && p.started());
    response(p, "/ready", 14005, 204);
    assert(response(p, "/live", 14005, 500).warning && p.ready());
    auto req = p.start_due(15005);
    assert(req && p.observe(15010, true).changed && !p.ready());
    assert(!p.start_due(90000) && req->status == ProbeRequest::kCancelled);
    req->finish(204);
    assert(p.observe(91000, false).changed && !p.ready() && p.started());
    response(p, "/ready", 91000, 200);
    response(p, "/live", 91000, 200);
    assert(!p.ready());
    response(p, "/ready", 92000, 200);
    assert(p.ready());
}

void deadline() {
    for (const auto* field : {"startupProbe", "livenessProbe"}) {
        ContainerProbes p(plan(std::string("\"") + field + R"(":{"httpGet":{"port":8080},"failureThreshold":2,"periodSeconds":1})"), 0);
        auto req = p.start_due(0);
        assert(req && req->deadline_ms == 1000 && !p.start_due(999));
        assert(!p.observe(999, false).warning);
        assert(p.observe(1000, false).warning);
        req->finish(200);
        assert(req->status == ProbeRequest::kTimeout);
        const auto fail = response(p, "/", 1000, ProbeRequest::kNoHandler);
        assert(fail.stop && !fail.warning && fail.message().find("k32_handle") != std::string::npos);
    }
    ContainerProbes p(plan(R"("livenessProbe":{"httpGet":{"port":8080}})"), 0);
    auto req = p.start_due(0);
    req->finish(200);
    // A reply received within the deadline counts even if an API write
    // delays the kubelet's next observation.
    assert(p.observe(2000, false).code == 200 && p.ready() && !p.start_due(9999));

    // An in-flight readiness request must not extend a liveness deadline.
    ContainerProbes concurrent(plan(R"(
        "readinessProbe":{"httpGet":{"port":"web","path":"/ready"},"timeoutSeconds":60},
        "livenessProbe":{"httpGet":{"port":"web","path":"/live"},"periodSeconds":1,"failureThreshold":2})"), 0);
    auto slow = concurrent.start_due(0);
    auto fast = concurrent.start_due(0);
    assert(slow && fast && slow->path == "/ready" && fast->path == "/live" && !concurrent.start_due(0));
    assert(concurrent.observe(1000, false).warning && fast->status == ProbeRequest::kTimeout);
    assert(concurrent.start_due(1000));
    assert(concurrent.observe(2000, false).stop && slow->status == ProbeRequest::kPending);
}
} // namespace

int main() {
    admission();
    startup_and_readiness();
    deadline();
    std::cout << "HTTP probe admission, timing, thresholds and checkpoint recovery passed\n";
}
