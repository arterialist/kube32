// Authorization must agree with discovery, the actual resource route and
// the target namespace, including delegated create and subresource access.
#include "api_test_cluster.hpp"
#include "api/access_control.hpp"
#include "osal/tls.hpp"

#include <atomic>
#include <set>
#include <thread>

using namespace kube32;
using namespace kube32::test;

namespace {
const std::string admin = "operator-test-only";
const std::string sa = "/api/v1/namespaces/default/serviceaccounts";
const std::string issue = sa + "/field/token";
const std::string core = "/api/v1/namespaces/lab/";
const std::string rbac = "/apis/rbac.authorization.k8s.io/v1/namespaces/lab/";
const std::string roles = rbac + "roles";
const std::string bindings = rbac + "rolebindings";
const std::string account = R"({"metadata":{"name":"field"}})";
const std::string bind = R"({"metadata":{"name":"observer"},"roleRef":{"apiGroup":"rbac.authorization.k8s.io",
    "kind":"Role","name":"observe"},"subjects":[{"kind":"ServiceAccount","name":"field","namespace":"default"}]})";
const std::string observe = R"({"metadata":{"name":"observe"},"rules":[
    {"apiGroups":[""],"resources":["pods/log"],"verbs":["get"]},
    {"apiGroups":[""],"resources":["pods/eviction"],"verbs":["create"],"resourceNames":["echo"]},
    {"apiGroups":["apps"],"resources":["deployments/scale"],"verbs":["get","patch"]},
    {"apiGroups":[""],"resources":["configmaps"],"verbs":["get","list","watch","create"],"resourceNames":["offset"]},
    {"apiGroups":["events.k8s.io"],"resources":["events"],"verbs":["list"]}]})";

void admission() {
    Cluster c;
    c.ok(HttpMethod::Post, "/api/v1/namespaces", R"({"metadata":{"name":"lab"}})");
    auto user = c.ok(HttpMethod::Post, sa, account);
    assert(!user.get("metadata")->get_string("uid").empty());
    assert(c.call(HttpMethod::Post, issue, R"({"spec":{}})").status_code == 403);
    for (const char* bad : {R"({"automountServiceAccountToken":true})", R"({"secrets":[{"name":"key"}]})",
                            R"({"imagePullSecrets":"not supported"})"}) {
        assert(c.call(HttpMethod::Patch, sa + "/field", bad).status_code == 422);
    }
    assert(c.call(HttpMethod::Post, sa, R"({"metadata":{"name":"Invalid:Account"}})").status_code == 422);
    for (const char* bad : {
             R"({"verbs":["get"],"apiGroups":[""]})",
             R"({"verbs":[],"apiGroups":[""],"resources":["pods"]})",
             R"({"verbs":["get"],"apiGroups":[""],"resources":["pods"],"resourceNames":"echo"})",
             R"({"verbs":["get"],"apiGroups":[""],"resources":["pods"],"nonResourceURLs":["/metrics"]})"}) {
        auto body = std::string(R"({"metadata":{"name":"observe"},"rules":[)") + bad + "]}";
        assert(c.call(HttpMethod::Post, roles, body).status_code == 422);
    }
    c.ok(HttpMethod::Post, roles + "?dryRun=All", observe);
    assert(!c.count(models::kRoles));
    c.ok(HttpMethod::Post, roles, observe);
    c.ok(HttpMethod::Post, bindings, bind);
    for (const char* bad : {
             R"({"roleRef":{"name":"escalate"}})", R"({"roleRef":{"kind":"ClusterRole"}})", R"({"roleRef":null})",
             R"({"subjects":[{"kind":"User","name":"other"}]})",
             R"({"subjects":[{"kind":"ServiceAccount","name":"other","namespace":"bad/name"}]})"}) {
        assert(c.call(HttpMethod::Patch, bindings + "/observer", bad).status_code == 422);
    }
    const auto role = c.ok(HttpMethod::Get, "/apis/rbac.authorization.k8s.io/v1/roles");
    assert(role.get_string("kind") == "RoleList" && role.get("items")->items().size() == 1);
    c.ok(HttpMethod::Delete, "/api/v1/namespaces/lab");
    c.drain();
    assert(!c.count(models::kRoles) && !c.count(models::kRoleBindings));
    assert(c.count(models::kServiceAccounts) == 1);
}

struct Secure {
    Cluster c;
    std::unique_ptr<osal::TlsServer> tls;
    Secure() {
        std::string error;
        tls = osal::TlsServer::create({"localhost"}, {}, nullptr, nullptr, error);
        assert(tls);
        c.ok(HttpMethod::Post, "/api/v1/namespaces", R"({"metadata":{"name":"lab"}})");
        c.ok(HttpMethod::Post, sa, account);
        c.ok(HttpMethod::Post, roles, observe);
        c.ok(HttpMethod::Post, bindings, bind);
        c.api.set_bearer_token(admin);
    }
    api::HttpResponse run(const std::string& token, HttpMethod method, const std::string& path, const std::string& body = "",
                          const std::string& patch_type = "application/merge-patch+json") {
        api::HttpRequest req;
        req.method = method;
        req.body = body;
        req.authorization = "Bearer " + token;
        req.tls = tls.get();
        api::normalize_uri(path, req.path, req.query_string);
        req.content_type = method == HttpMethod::Patch ? patch_type : "application/json";
        mem::MonotonicArena arena;
        return c.api.handle_request(req, arena);
    }
    std::string mint(const std::string& body = R"({"spec":{}})") {
        auto res = run(admin, HttpMethod::Post, issue, body);
        assert(res.status_code == 201);
        auto doc = parse(res.body);
        assert(doc.get_string("kind") == "TokenRequest");
        const auto token = doc.get("status")->get_string("token");
        assert(!token.empty());
        return token;
    }
};

void apply_permissions() {
    Secure s;
    const auto token = s.mint();
    const auto path = core + "configmaps/site?fieldManager=field";
    const auto patch = [&]() {
        return s.run(token, HttpMethod::Patch, path,
                     R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"site"},"data":{"id":"3"}})",
                     "application/apply-patch+yaml").status_code;
    };
    auto grant = [&](const std::string& verbs) {
        assert(s.run(admin, HttpMethod::Patch, roles + "/observe",
                     R"({"rules":[{"apiGroups":[""],"resources":["configmaps"],"verbs":[)" +
                     verbs + "]}]}").status_code == 200);
    };
    grant(R"("patch")");
    assert(patch() == 403);
    assert(!s.c.present("/registry/configmaps/lab/site"));
    grant(R"("create")");
    assert(patch() == 403);
    grant(R"("create","patch")");
    assert(patch() == 201);
    grant(R"("patch")");
    assert(patch() == 200);
}

void observe_permissions() {
    Secure s;
    const auto token = s.mint();
    api::AccessControl acl(*s.c.store);
    api::Account user{"default", "field", "uid", {}};
    auto can = [&](HttpMethod method, const std::string& uri) {
        api::HttpRequest req;
        req.method = method;
        api::normalize_uri(uri, req.path, req.query_string);
        return acl.permits(user, req, api::RouteHandler::match_route(req.path));
    };
    assert(can(HttpMethod::Get, core + "pods/echo/log"));
    assert(!can(HttpMethod::Get, core + "pods/echo/log?watch=1"));
    assert(!can(HttpMethod::Get, core + "pods/echo") && !can(HttpMethod::Get, core + "pods/echo/status"));
    assert(can(HttpMethod::Post, core + "pods/echo/eviction"));
    assert(!can(HttpMethod::Post, core + "pods/other/eviction"));
    const std::string deployment = "/apis/apps/v1/namespaces/lab/deployments/echo";
    assert(can(HttpMethod::Patch, deployment + "/scale") && !can(HttpMethod::Patch, deployment));
    assert(!can(HttpMethod::Get, deployment + "/status"));
    assert(!can(HttpMethod::Get, core + "events") && can(HttpMethod::Get, "/apis/events.k8s.io/v1/namespaces/lab/events"));
    assert(!can(HttpMethod::Post, core + "configmaps?fieldSelector=metadata.name%3Doffset"));
    assert(!can(HttpMethod::Get, core + "configmaps?fieldSelector=metadata.name%21%3Doffset"));
    assert(can(HttpMethod::Get, core + "configmaps?watch=true&fieldSelector=metadata.name%3D%3Doffset"));
    assert(s.run(token, HttpMethod::Get, core + "configmaps/offset").status_code == 404);
    assert(s.run(token, HttpMethod::Post, core + "configmaps", R"({"metadata":{"name":"offset"}})").status_code == 403);
    auto patch = R"({"rules":[{"apiGroups":["*"],"resources":["*"],"verbs":["*"]}]})";
    assert(s.run(admin, HttpMethod::Patch, roles + "/observe", patch).status_code == 200);
    assert(s.run(token, HttpMethod::Post, core + "configmaps", R"({"metadata":{"name":"offset"}})").status_code == 201);
    assert(s.run(token, HttpMethod::Delete, roles + "/observe").status_code == 403);
    assert(s.run(token, HttpMethod::Post, bindings, "{}").status_code == 403);
    assert(s.run(token, HttpMethod::Post, core + "serviceaccounts/other/token", "{}").status_code == 403);
    assert(s.run(token, HttpMethod::Get, "/api/v1/configmaps").status_code == 403);
    assert(s.run(token, HttpMethod::Get, "/api/v1/namespaces/default/configmaps").status_code == 403);
    assert(s.run(token, HttpMethod::Post, "/apis/kube32.io/v1/firmwarerollouts", "{}").status_code == 403);
    assert(s.run(token, HttpMethod::Get, "/metrics").status_code == 403);
    assert(s.run(token, HttpMethod::Get, "/api").status_code == 200);
    const auto review = [&](const std::string& group, const std::string& resource) {
        auto body = R"({"spec":{"resourceAttributes":{"namespace":"lab","verb":"get","group":")" +
                    group + R"(","resource":")" + resource + R"("}}})";
        auto resp = s.run(token, HttpMethod::Post, "/apis/authorization.k8s.io/v1/selfsubjectaccessreviews", body);
        assert(resp.status_code == 201);
        return parse(resp.body).get("status")->get_bool("allowed");
    };
    assert(review("", "pods"));
    assert(!review("", "namespaces") && !review("", "nodes"));
    assert(!review("metrics.k8s.io", "nodes") && !review("kube32.io", "firmwarerollouts"));
    api::HttpRequest proxy;
    proxy.tls = s.tls.get();
    proxy.authorization = "Bearer " + token;
    assert(!s.c.api.authenticated(proxy)); // Administrative streaming endpoints.
    assert(s.run(admin, HttpMethod::Delete, "/api/v1/namespaces/lab").status_code == 202);
    s.c.drain();
    assert(s.run(token, HttpMethod::Get, core + "configmaps").status_code == 403);
}

void concurrent_grants() {
    Secure s;
    api::AccessControl access(*s.c.store);
    api::HttpRequest req;
    req.tls = s.tls.get();
    req.method = HttpMethod::Post;
    req.body = R"({"spec":{}})";
    auto issued = access.issue(req, api::RouteHandler::match_route(issue), false);
    assert(issued.status_code == 201);
    req.method = HttpMethod::Get;
    req.body.clear();
    req.authorization = "Bearer " + parse(issued.body).get("status")->get_string("token");
    const auto allowed = core + "configmaps/offset", denied = core + "configmaps/other";
    const auto target = api::RouteHandler::match_route(allowed);
    const auto other = api::RouteHandler::match_route(denied);
    api::Account original;
    assert(access.authenticate(req, original) && access.permits(original, req, target));
    std::atomic<bool> stop{false};
    std::atomic<unsigned> checks{0};
    auto reader = [&] {
        while (!stop.load()) {
            api::Account fresh;
            if (!access.authenticate(req, fresh)) continue;
            assert(!access.permits(fresh, req, other));
            access.permits(fresh, req, target);
            ++checks;
        }
    };
    std::thread first(reader), second(reader);
    while (!checks.load()) std::this_thread::yield();
    for (unsigned i = 0; i < 30; ++i) {
        assert(s.run(admin, HttpMethod::Patch, bindings + "/observer", R"({"subjects":[]})").status_code == 200);
        assert(!original.grant.valid());
        api::Account before;
        assert(access.authenticate(req, before) && !access.permits(before, req, target));
        assert(s.run(admin, HttpMethod::Patch, bindings + "/observer", bind).status_code == 200);
        assert(!before.grant.valid());
        api::Account after;
        assert(access.authenticate(req, after) && access.permits(after, req, target));
    }
    stop.store(true);
    first.join();
    second.join();
    api::Account active;
    assert(access.authenticate(req, active));
    // A UID replacement also invalidates an open stream when there is no
    // intervening Deleted event.
    assert(s.c.store->put(std::string(models::kServiceAccounts) + "default/field",
                          R"({"metadata":{"uid":"replacement"}})", true).ok());
    assert(!active.grant.valid() && !access.authenticate(req, active));
}

void expiry_and_limits() {
    Secure s;
    for (const char* body : {R"({"spec":{"expirationSeconds":0}})", R"({"spec":{"expirationSeconds":0.2}})",
                             R"({"spec":{"attestations":{"claims":[]}}})",
                             R"({"spec":{"boundObjectRef":{"kind":"Pod","apiVersion":2,"name":"p"}}})",
                             R"({"spec":{"audiences":["foreign"]}})", R"({"spec":{"boundObjectRef":{"kind":"Node","name":"n"}}})"})
        assert(s.run(admin, HttpMethod::Post, issue, body).status_code == 422);
    const auto before = s.c.store->current_version();
    std::set<std::string> issued;
    for (int n = 0; n < 32; ++n) assert(issued.insert(s.mint()).second);
    assert(s.run(admin, HttpMethod::Post, issue, R"({"spec":{}})").status_code == 429);
    assert(s.c.store->current_version() == before);
    assert(s.run(*issued.begin(), HttpMethod::Get, "/api").status_code == 200);
    assert(s.run(admin, HttpMethod::Delete, sa + "/field").status_code == 200);
    assert(s.run(admin, HttpMethod::Post, sa, account).status_code == 201);
    for (const auto& stale : issued) assert(s.run(stale, HttpMethod::Get, "/api").status_code == 401);
    auto token = s.mint();
    assert(!issued.count(token));
    assert(s.run(token, HttpMethod::Get, "/api").status_code == 200);
    s.c.api.set_bearer_token("rotated-admin-credential");
    assert(s.run(token, HttpMethod::Get, "/api").status_code == 401);
}

} // namespace

int main() {
    admission();
    if (osal::tls_available()) {
        observe_permissions();
        apply_permissions();
        concurrent_grants();
        expiry_and_limits();
    }
    std::cout << "ServiceAccount identity, namespace RBAC, revocation and token limits passed\n";
}
