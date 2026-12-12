// A legacy client lists every group/version. A current client asks only
// for /api and /apis. Both paths must describe the same resources.
#include "api_test_cluster.hpp"

#include <map>
#include <set>

using namespace kube32;
using namespace kube32::test;

namespace {

constexpr auto v2 = "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList";

api::HttpResponse read(Cluster& c, const std::string& path, const std::string& accept,
                       HttpMethod method = HttpMethod::Get) {
    api::HttpRequest req;
    req.path = path;
    req.method = method;
    req.accept = accept;
    mem::MonotonicArena arena;
    return c.api.handle_request(req, arena);
}

void negotiate(Cluster& c) {
    for (const auto* path : {"/api", "/apis"}) {
        for (std::string accept : {std::string(v2), std::string(v2) + ",application/json",
                 std::string(v2) + ";profile=nopeer,application/json",
                 std::string("Application/JSON; As=\"APIGroupDiscoveryList\";v=v2; G = apidiscovery.k8s.io"),
                 "application/json;q=0.2, " + std::string(v2) + ";q=0.8"}) {
            const auto reply = read(c, path, accept);
            assert(reply.status_code == 200 && reply.content_type == v2 && reply.vary_accept);
            assert(parse(reply.body).get_string("apiVersion") == "apidiscovery.k8s.io/v2");
            const auto head = read(c, path, accept, HttpMethod::Head);
            assert(head.status_code == 200 && head.content_type == v2 && head.vary_accept && head.body.empty());
        }
        for (const auto* accept : {"", "*/*", "application/json", "application/json;as=APIGroupDiscoveryList",
                                   "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList;q=0,application/json",
                                   "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList;q=2",
                                   "application/json;g=other;v=v2;as=APIGroupDiscoveryList",
                                   "application/json;g=apidiscovery.k8s.io;v=v2,application/json;as=APIGroupDiscoveryList",
                                   "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryListExtra"}) {
            const auto reply = read(c, path, accept);
            assert(reply.status_code == 200 && reply.content_type == "application/json");
            assert(parse(reply.body).get_string("kind") != "APIGroupDiscoveryList");
        }
        assert(read(c, path, v2, HttpMethod::Delete).status_code == 405);
    }
    assert(read(c, "/apis/apps/v1", v2).content_type == "application/json");
    for (const auto* path : {"/apis/unknown", "/apis/apps/v2", "/apis/batch/v1/unknown", "/apis/rbac.authorization.k8s.io/v2"})
        assert(read(c, path, v2).status_code == 404);
}

void equivalent(const JsonValue& legacy, const JsonValue& modern, const std::string& group,
                const std::string& version, const JsonValue& parent) {
    const auto& kind = *modern.get("responseKind");
    assert(kind.get_string("kind") == legacy.get_string("kind"));
    assert(kind.get_string("group") == legacy.get_string("group", group));
    assert(kind.get_string("version") == legacy.get_string("version", version));
    assert(parent.get_string("scope") == (legacy.get_bool("namespaced") ? "Namespaced" : "Cluster"));
    for (const auto* key : {"verbs", "shortNames", "categories"}) {
        const auto *a = legacy.get(key), *b = modern.get(key);
        assert((!a && !b) || (a && b && models::json_equal(*a, *b)));
    }
}

void compare(Cluster& c) {
    std::set<std::string> groups{""};
    const auto named = c.ok(HttpMethod::Get, "/apis");
    for (const auto& g : named.get("groups")->arr_val) {
        const auto name = g.get_string("name");
        assert(groups.insert(name).second);
        const auto standalone = c.ok(HttpMethod::Get, "/apis/" + name);
        assert(standalone.get_string("kind") == "APIGroup" && standalone.get_string("name") == name);
        assert(models::json_equal(*g.get("preferredVersion"), *standalone.get("preferredVersion")));
    }
    size_t total = 0;
    for (const auto* path : {"/api", "/apis"}) {
        const auto doc = parse(read(c, path, v2).body);
        assert(doc.get_string("kind") == "APIGroupDiscoveryList");
        for (const auto& g : doc.get("items")->arr_val) {
            const auto name = g.get("metadata")->get_string("name");
            assert(name.empty() == (std::string_view(path) == "/api"));
            assert(groups.erase(name) == 1);
            for (const auto& v : g.get("versions")->arr_val) {
                const auto version = v.get_string("version");
                assert(v.get_string("freshness") == "Current");
                auto legacy = c.ok(HttpMethod::Get, (name.empty() ? "/api/" : "/apis/" + name + "/") + version);
                std::map<std::string, const JsonValue*> resources;
                for (const auto& item : legacy.get("resources")->arr_val) {
                    assert(resources.emplace(item.get_string("name"), &item).second);
                    ++total;
                }
                for (const auto& r : v.get("resources")->arr_val) {
                    const auto parent = r.get_string("resource");
                    const auto& original = *resources.at(parent);
                    assert(r.get_string("singularResource") == original.get_string("singularName"));
                    equivalent(original, r, name, version, r);
                    resources.erase(parent);
                    if (const auto* children = r.get("subresources")) {
                        for (const auto& sub : children->arr_val) {
                            const auto key = parent + "/" + sub.get_string("subresource");
                            equivalent(*resources.at(key), sub, name, version, r);
                            resources.erase(key);
                        }
                    }
                }
                assert(resources.empty());
            }
        }
    }
    assert(groups.empty() && total >= 52);
    std::cout << total << " resources agree between legacy and v2 discovery\n";
}

} // namespace

int main() {
    Cluster c;
    negotiate(c);
    compare(c);
}
