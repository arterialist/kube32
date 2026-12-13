// A control plane, its journal and a pair of independent worker identities.
// No admin token is ever provisioned on a worker under test.
#include "api_test_cluster.hpp"
#include "api/worker_access.hpp"
#include "net/kubelet_endpoint.hpp"
#include "osal/tls.hpp"

#include <algorithm>
#include <thread>

using namespace kube32;
using namespace kube32::test;

namespace {
using Method = HttpMethod;
const std::string admin = "unit-test-only-administrator";
const std::string credentials = "/apis/kube32.io/v1/workercredentials";
const std::string item = credentials + "/lab-a";
const std::string nodes = "/api/v1/nodes";
const std::string node = nodes + "/lab-a";
const std::string core = "/api/v1/namespaces/default";
const std::string pod = core + "/pods/relay";
const std::string leases = "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases";
const std::string enrollment = R"({"metadata":{"name":"lab-a"}})";
const std::string registration = R"({
  "kind":"Node","apiVersion":"v1",
  "metadata":{"name":"lab-a","labels":{"kubernetes.io/hostname":"lab-a","node-role.kubernetes.io/worker":""},
              "annotations":{"kube32.io/kubelet-ca":"boot-one\n"}},
  "status":{"addresses":[{"type":"InternalIP","address":"192.0.2.8"}]}})";

struct Fixture {
    Cluster c;
    std::unique_ptr<osal::TlsServer> tls;
    explicit Fixture(storage::FlashRegion* region = nullptr) : c(region) {
        std::string error;
        tls = osal::TlsServer::create({"localhost"}, {}, nullptr, nullptr, error);
        assert(tls);
        c.api.set_bearer_token(admin);
    }

    api::HttpResponse send(const std::string& token, Method method, const std::string& path, const std::string& body = "",
                           bool secure = true) {
        api::HttpRequest req;
        req.method = method;
        req.body = body;
        req.authorization = "Bearer " + token;
        req.tls = secure ? tls.get() : nullptr;
        api::normalize_uri(path, req.path, req.query_string);
        req.content_type = method == Method::Patch ? "application/strategic-merge-patch+json" : "application/json";
        mem::MonotonicArena arena;
        return c.api.handle_request(req, arena);
    }

    JsonValue expect(int code, const std::string& token, Method method, const std::string& path, const std::string& body = "") {
        auto r = send(token, method, path, body);
        if (r.status_code != code) std::cerr << path << " expected " << code << " got " << r.status_code << '\n';
        assert(r.status_code == code);
        if (path.rfind(credentials, 0) == 0 && code < 300) {
            assert(r.no_store && r.body.find("verifier") == std::string::npos);
            if (method == Method::Get || method == Method::Delete) assert(r.body.find("k32w1.") == std::string::npos);
        }
        return parse(r.body);
    }

    std::string issue(const std::string& name = "lab-a") {
        auto obj = expect(201, admin, Method::Post, credentials, R"({"metadata":{"name":")" + name + R"("}})");
        auto token = obj.get("status")->get_string("token");
        assert(api::worker_token_name(token) == name && token.size() <= 128);
        return token;
    }
};

void persistence_and_rotation() {
    storage::RamFlashRegion flash(64 * 4096);
    std::string original, replacement, callback;
    net::KubeletEndpoint old;
    {
        Fixture f(&flash);
        assert(f.send(admin, Method::Post, credentials, enrollment, false).status_code == 403);
        f.expect(422, admin, Method::Post, credentials, R"({"metadata":{"name":"invalid/name"}})");
        f.expect(422, admin, Method::Post, credentials, R"({"metadata":{"name":"Upper"}})");
        auto preview = f.expect(201, admin, Method::Post, credentials + "?dryRun=All", enrollment);
        assert(!preview.get("status"));
        f.expect(404, admin, Method::Get, item);
        original = f.issue();
        f.expect(409, admin, Method::Post, credentials, enrollment);
        f.expect(403, original, Method::Post, credentials, enrollment);
        f.expect(403, original, Method::Get, credentials);
        f.expect(401, original + "1", Method::Get, node);
        assert(f.send(original, Method::Get, node, "", false).status_code == 401);
        auto list = f.expect(200, admin, Method::Get, credentials);
        assert(list.get("items")->items().size() == 1);
        assert(!list.get("items")->items()[0].get("status"));
        f.expect(201, original, Method::Post, nodes, registration);
        old = net::KubeletEndpoint::from_node(f.expect(200, original, Method::Get, node));
        assert(old.worker_binding && !old.worker_binding->empty());
        assert(api::kubelet_callback_token(*f.c.store, "lab-a", old, admin, callback));
        assert(callback != original && callback != admin && !callback.empty());
        std::string serving;
        assert(api::worker_serving_token(original, "boot-one\r\n", serving) && serving == callback);
        assert(api::worker_serving_token(original, "boot-two\n", serving) && serving != callback);
        f.expect(401, callback, Method::Get, node);
        auto missing = old;
        missing.worker_binding.reset();
        assert(!api::kubelet_callback_token(*f.c.store, "lab-a", missing, admin, serving));
        // Scan physical journal bytes, including older records.
        const auto& b = flash.bytes();
        for (const auto* text : {&original, &callback})
            assert(std::search(b.begin(), b.end(), text->begin(), text->end()) == b.end());
    }
    {
        Fixture f(&flash);
        f.expect(200, original, Method::Get, node);
        std::string after;
        assert(api::kubelet_callback_token(*f.c.store, "lab-a", old, admin, after) && after == callback);
        auto public_record = f.expect(200, admin, Method::Get, item);
        assert(!public_record.get("status"));
        f.expect(409, admin, Method::Put, item, enrollment);
        auto rotated = f.expect(200, admin, Method::Put, item, public_record.to_string());
        assert(rotated.get("metadata")->get_string("uid") == public_record.get("metadata")->get_string("uid"));
        replacement = rotated.get("status")->get_string("token");
        assert(replacement != original && api::worker_token_name(replacement) == "lab-a");
        f.expect(409, admin, Method::Put, item, public_record.to_string());
        f.expect(409, admin, Method::Delete, item, R"({"preconditions":{"uid":"gone"}})");
        f.expect(401, original, Method::Get, node);
        assert(!api::kubelet_callback_token(*f.c.store, "lab-a", old, admin, after));
        f.expect(403, replacement, Method::Patch, node, R"({"status":{"conditions":[]}})");
        f.expect(200, replacement, Method::Patch, node, registration);
        auto target = net::KubeletEndpoint::from_node(f.expect(200, admin, Method::Get, node));
        assert(api::kubelet_callback_token(*f.c.store, "lab-a", target, admin, after));
        assert(after != admin && after != callback);
    }
    {
        Fixture f(&flash);
        f.expect(401, original, Method::Get, node);
        auto target = net::KubeletEndpoint::from_node(f.expect(200, replacement, Method::Get, node));
        f.expect(200, admin, Method::Delete, item + "?dryRun=All");
        f.expect(200, replacement, Method::Get, node);
        f.expect(200, admin, Method::Delete, item);
        f.expect(401, replacement, Method::Get, node);
        assert(!api::kubelet_callback_token(*f.c.store, "lab-a", target, admin, callback));
    }
    Fixture f(&flash);
    f.expect(401, replacement, Method::Get, node);
    assert(f.expect(200, admin, Method::Get, credentials).get("items")->items().empty());
}

void node_policy() {
    Fixture f;
    const auto a = f.issue(), b = f.issue("lab-b");
    f.expect(403, b, Method::Post, nodes, registration);
    f.expect(403, a, Method::Post, nodes, enrollment);
    f.expect(201, a, Method::Post, nodes, registration);
    f.expect(403, b, Method::Get, node);
    f.expect(403, b, Method::Patch, node, registration);
    f.expect(403, a, Method::Delete, node);
    f.expect(403, a, Method::Get, nodes);
    f.expect(201, admin, Method::Post, nodes,
             R"({"metadata":{"name":"primary","labels":{"node-role.kubernetes.io/control-plane":""}}})");
    f.expect(422, admin, Method::Post, credentials, R"({"metadata":{"name":"primary"}})");
    f.expect(403, a, Method::Get, "/metrics");
    f.expect(403, a, Method::Post, core + "/serviceaccounts/default/token", "{}");
    f.expect(403, a, Method::Post, "/apis/metrics.k8s.io/v1beta1/nodes/lab-b", "{}");
    f.expect(200, admin, Method::Patch, node,
             R"({"metadata":{"labels":{"rack":"north"},"annotations":{"kube32.io/firmware":"wanted"}},"spec":{"unschedulable":true}})");
    for (const auto* patch : {
        R"({"metadata":{"labels":{"rack":"south"}}})", R"({"metadata":{"labels":null}})",
        R"({"metadata":{"annotations":{"kube32.io/worker-credential":null}}})",
        R"({"metadata":{"annotations":{"kube32.io/firmware":"other"}}})",
        R"({"metadata":{"annotations":null}})", R"({"metadata":{"labels":{"node-role.kubernetes.io/control-plane":""}}})",
        R"({"metadata":{"labels":{"kubernetes.io/hostname":"lab-b"}}})",
        R"({"metadata":{"labels":{"node-restriction.kubernetes.io/secure":"yes"}}})",
        R"({"metadata":{"name":"lab-a"},"metadata":{"name":"lab-b"}})", R"({"metadata":{"annotations":{"$patch":"replace"}}})",
        R"({"status":null})", R"({"status":[]})", R"({"metadata":{"annotations":{"kube32.io/kubelet-ca":null}}})",
        R"({"spec":{"unschedulable":false}})", R"({"spec":{"taints":[]}})", R"({"$patch":"replace"})",
        R"([{"op":"remove","path":"/spec"}])"})
        f.expect(403, a, Method::Patch, node, patch);
    f.expect(200, a, Method::Patch, node, registration);
    auto patched = f.expect(200, a, Method::Patch, node,
        R"({"metadata":{"annotations":{"kube32.io/free-peripherals":"inventory"},"labels":{"i2c.kube32.io/0x76":"bus-0"}}})");
    assert(patched.get("metadata")->get("labels")->get_string("rack") == "north");
    assert(patched.get("metadata")->get("annotations")->get_string("kube32.io/firmware") == "wanted");
    assert(patched.get("spec")->get_bool("unschedulable"));

    const auto lease = R"({"metadata":{"name":"lab-a","namespace":"kube-node-lease"},
        "spec":{"holderIdentity":"lab-a","leaseDurationSeconds":45}})";
    f.expect(403, b, Method::Post, leases, lease);
    f.expect(201, a, Method::Post, leases, lease);
    f.expect(403, b, Method::Put, leases + "/lab-a", lease);
    f.expect(200, a, Method::Put, leases + "/lab-a", lease);
    f.expect(403, a, Method::Put, leases + "/lab-b", lease);
    f.expect(403, a, Method::Put, leases + "/lab-a",
             R"({"metadata":{"name":"lab-a","namespace":"kube-node-lease"},"spec":{"holderIdentity":"lab-b","leaseDurationSeconds":45}})");
    f.expect(403, a, Method::Put, leases + "/lab-a",
             R"({"metadata":{"name":"lab-a","namespace":"kube-node-lease"},"spec":{"holderIdentity":"lab-a","leaseDurationSeconds":301}})");
    const auto event = R"({"metadata":{"namespace":"default"},"involvedObject":{"kind":"Node","name":"lab-a"},
            "reason":"FirmwareDownloading","message":"installing","type":"Normal","reportingComponent":"kubelet",
            "reportingInstance":"lab-a","source":{"component":"kubelet","host":"lab-a"}})";
    f.expect(403, b, Method::Post, core + "/events", event);
    f.expect(201, a, Method::Post, core + "/events", event);
    f.expect(200, admin, Method::Patch, node, R"({"metadata":{"labels":{"node-role.kubernetes.io/master":""}}})");
    f.expect(403, a, Method::Patch, node, registration);
}

void pod_policy() {
    Fixture f;
    const auto a = f.issue(), b = f.issue("lab-b");
    const std::string secret = core + "/secrets/reading", map = core + "/configmaps/site";
    f.expect(201, admin, Method::Post, core + "/secrets", R"({"metadata":{"name":"reading"},"data":{"value":"MTIz"}})");
    f.expect(201, admin, Method::Post, core + "/configmaps", R"({"metadata":{"name":"site"},"data":{"location":"KL"}})");
    f.expect(403, a, Method::Get, secret);
    const auto json = R"({"metadata":{"name":"relay","namespace":"default","uid":"relay-1",
            "annotations":{"private":"hide","kube32.io/restore-from":"saved"},"labels":{"app":"demo"}},
        "spec":{"nodeName":"lab-a","containers":[{"name":"echo","image":"embedded/echo",
            "ports":[{"name":"http","containerPort":80}],"envFrom":[{"configMapRef":{"name":"site"}}],
            "env":[{"name":"KEY","valueFrom":{"secretKeyRef":{"name":"reading","key":"value"}}}]}]}})";
    const std::string key = "/registry/pods/default/relay";
    assert(f.c.store->put(key, json, false).ok());
    f.expect(200, a, Method::Get, secret);
    f.expect(200, a, Method::Get, map);
    f.expect(403, b, Method::Get, secret);
    f.expect(403, b, Method::Get, map);
    f.expect(403, a, Method::Get, "/api/v1/namespaces/lab/secrets/reading");
    f.expect(403, a, Method::Get, core + "/secrets");
    f.expect(403, a, Method::Get, "/api/v1/pods");
    f.expect(403, a, Method::Get, "/api/v1/pods?fieldSelector=spec.nodeName%3Dlab-b");
    f.expect(403, a, Method::Get, "/api/v1/pods?fieldSelector=spec.nodeName%3Dlab-a&watch=true");
    f.expect(403, a, Method::Get, "/api/v1/pods?fieldSelector=spec.nodeName%3Dlab-a&resourceVersion=1");
    const auto list = f.expect(200, a, Method::Get, "/api/v1/pods?fieldSelector=spec.nodeName%3Dlab-a");
    assert(list.get("items")->items().size() == 1);
    f.expect(200, a, Method::Get, pod);
    f.expect(403, b, Method::Get, pod);
    f.expect(403, b, Method::Get, core + "/pods");
    const auto peer = f.expect(200, b, Method::Get, core + "/pods?fieldSelector=metadata.name%3Drelay");
    const auto& row = peer.get("items")->items().front();
    assert(row.get("metadata")->get("labels")->get_string("app") == "demo");
    assert(!row.get("metadata")->get("annotations") && !row.get("status"));
    const auto& fields = row.get("spec")->get("containers")->items().front();
    assert(fields.get("ports")->items().front().get_int("containerPort") == 80 && !fields.get("env") && !fields.get("image"));
    const auto patch = R"({"metadata":{"uid":"relay-1"},"status":{"phase":"Running"}})";
    f.expect(403, b, Method::Patch, pod + "/status?nodeName=lab-b", patch);
    f.expect(403, b, Method::Patch, pod + "/status?nodeName=lab-a", patch);
    f.expect(403, a, Method::Patch, pod, patch);
    f.expect(403, a, Method::Patch, pod + "/status", patch);
    for (const auto* bad : {R"({"metadata":{"uid":"relay-1"},"status":null})",
                            R"({"metadata":{"uid":"relay-1","uid":"other"},"status":{}})",
                            R"({"metadata":{"uid":"relay-1","namespace":null},"status":{}})"})
        f.expect(403, a, Method::Patch, pod + "/status?nodeName=lab-a", bad);
    f.expect(403, a, Method::Post, "/apis/kube32.io/v1/namespaces/default/devices/thermometer/activate?pod=default/relay", "{}");
    f.expect(200, a, Method::Patch, pod + "/status?nodeName=lab-a", patch);
    f.expect(403, b, Method::Post, pod + "/log", R"({"uid":"relay-1","m":"not mine"})");
    f.expect(409, a, Method::Post, pod + "/log", R"({"m":"missing identity"})");
    f.expect(403, a, Method::Delete, pod);
    f.expect(409, a, Method::Delete, pod + "?gracePeriodSeconds=0&nodeName=lab-a", R"({"preconditions":{"uid":"relay-1"}})");
    assert(f.c.store->remove(key).ok());
    f.expect(403, a, Method::Get, secret);
    f.expect(403, a, Method::Get, map);
}
} // namespace

int main() {
    if (!osal::tls_available()) return 0;
    persistence_and_rotation();
    node_policy();
    pod_policy();
    std::cout << "Worker enrollment, revocation, callback authentication and node-scoped access passed\n";
}
