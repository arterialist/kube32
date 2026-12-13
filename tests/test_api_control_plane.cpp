// API server behaviour kubectl relies on: bearer-token authentication,
// ?dryRun=All, limit/continue pagination, patch media types, JSON Patch, strict field
// validation of events.k8s.io Events, Endpoints and EndpointSlices computed
// from Services, metadata.generation, Deployment conditions, Lease renewTime
// stamping and timestamp backfill.

#include "api/route_handler.hpp"
#include "api/http_server.hpp"
#include "api/timestamp_backfill.hpp"
#include "api/watch_hub.hpp"
#include "controller/deployment_controller.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"
#include "storage/store.hpp"
#include "storage/flash_log.hpp"

#include <cassert>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace kube32;
using namespace kube32::api;

static HttpResponse call(RouteHandler& h, HttpMethod m, const std::string& path, const std::string& body = "",
                         const std::string& query = "", const std::string& auth = "", const std::string& content_type = "application/json",
                         bool table = false) {
    mem::MonotonicArena arena;
    HttpRequest req;
    req.method = m;
    req.path = path;
    req.query_string = query;
    req.body = body;
    req.authorization = auth;
    req.content_type = content_type;
    req.as_table = table;
    return h.handle_request(req, arena);
}

static models::JsonValue parse(const std::string& json) {
    models::JsonValue doc;
    std::string err;
    bool ok = models::parse_json(json, doc, err);
    assert(ok);
    return doc;
}

static std::unique_ptr<storage::Store> ram_store() {
    storage::StoreOptions o;
    o.enable_flash_persistence = false;
    return storage::create_radix_store(o);
}

static const char* kConfigMap = R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"settings"},"data":{"a":"1"}})";

static void test_volume_admission() {
    auto store = ram_store();
    RouteHandler h(*store);
    const std::string pods = "/api/v1/namespaces/default/pods";
    auto spec = [](const std::string& mount) {
        return R"({"volumes":[{"name":"data","persistentVolumeClaim":{"claimName":"samples","readOnly":true}}],
        "containers":[{"name":"app","image":"wasm://app","volumeMounts":[)" + mount + "]}]}";
    };
    for (const std::string& mount : {R"({"name":"missing","mountPath":"/data"})", R"({"name":"data","mountPath":"."})",
                                   R"({"name":"data","mountPath":"/data","readOnly":"yes"})",
                                   R"({"name":"data","mountPath":"/data","subPath":"logs"})"}) {
        const auto bad = spec(mount);
        assert(call(h, HttpMethod::Post, pods, R"({"metadata":{"name":"bad"},"spec":)" + bad + "}").status_code == 422);
        assert(call(h, HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments",
                    R"({"metadata":{"name":"bad"},"spec":{"template":{"spec":)" + bad + "}}}").status_code == 422);
    }
    auto body = R"({"metadata":{"name":"safe"},"spec":)" + spec(R"({"name":"data","mountPath":"/data"})") + "}";
    assert(call(h, HttpMethod::Post, pods, body).status_code == 201);
    for (auto change : {R"({"spec":{"volumes":null}})", R"({"spec":{"volumes":[{"name":"data","persistentVolumeClaim":{"claimName":"samples"}}]}})",
                        R"({"spec":{"volumes":[{"name":"data","persistentVolumeClaim":{"claimName":"other","readOnly":true}}]}})"})
        assert(call(h, HttpMethod::Patch, pods + "/safe", change).status_code == 422);
    assert(call(h, HttpMethod::Patch, pods + "/safe", R"({"metadata":{"labels":{"env":"prod"}}})").status_code == 200);
}

static void test_bearer_token_authentication() {
    std::cout << "[RUN] test_bearer_token_authentication" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    // Off by default: everything answers
    assert(call(h, HttpMethod::Get, "/api/v1/pods").status_code == 200);

    h.set_bearer_token("s3cret-token-0123456789");
    HttpResponse denied = call(h, HttpMethod::Get, "/api/v1/pods");
    assert(denied.status_code == 401);
    models::JsonValue st = parse(denied.body);
    assert(st.get_string("kind", "") == "Status" && st.get_string("reason", "") == "Unauthorized" && st.get_int("code", 0) == 401);
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "", "Bearer wrong-token").status_code == 401);
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "", "Bearer s3cret-token-0123456789x").status_code == 401);
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "", "Basic czNjcmV0").status_code == 401);
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "", "Bearer s3cret-token-0123456789").status_code == 200);
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "", "bearer  s3cret-token-0123456789 ").status_code == 200);
    // Watches and writes go through the same check
    assert(call(h, HttpMethod::Get, "/api/v1/pods", "", "watch=true").status_code == 401);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap).status_code == 401);
    // Probes and /version stay open
    for (const char* p : {"/healthz", "/livez", "/readyz", "/readyz/ping", "/version"}) {
        assert(call(h, HttpMethod::Get, p).status_code == 200);
    }
    HttpResponse review = call(h, HttpMethod::Post, "/apis/authorization.k8s.io/v1/selfsubjectaccessreviews",
                               R"({"spec":{"resourceAttributes":{"verb":"list","resource":"pods"}}})", "", "Bearer s3cret-token-0123456789");
    assert(review.status_code == 201 && review.body.find("\"allowed\":true") != std::string::npos);
    assert(call(h, HttpMethod::Post, "/apis/authorization.k8s.io/v1/selfsubjectaccessreviews", "{}").status_code == 401);
    std::cout << "[PASS] test_bearer_token_authentication" << std::endl;
}

static void test_dry_run_stores_nothing() {
    std::cout << "[RUN] test_dry_run_stores_nothing" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    const uint64_t v0 = store->current_version();

    HttpResponse created = call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap, "dryRun=All");
    assert(created.status_code == 201);
    models::JsonValue doc = parse(created.body);
    assert(!doc.get("metadata")->get_string("uid", "").empty());
    std::string out;
    assert(!store->get("/registry/configmaps/default/settings", out).ok());
    assert(store->current_version() == v0);

    const char* pod = R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":"p"},"spec":{"containers":[{"name":"c","image":"wasm://x"}]}})";
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/pods", pod, "dryRun=All").status_code == 201);
    assert(!store->get("/registry/pods/default/p", out).ok());
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap, "dryRun=Some").status_code == 400);

    // Against a stored object: conflicts are still reported, nothing changes
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap).status_code == 201);
    std::string before;
    store->get("/registry/configmaps/default/settings", before);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap, "dryRun=All").status_code == 409);
    HttpResponse patched = call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", R"({"data":{"a":"2"}})",
                                "dryRun=All", "", "application/merge-patch+json");
    assert(patched.status_code == 200 && patched.body.find("\"a\":\"2\"") != std::string::npos);
    assert(call(h, HttpMethod::Put, "/api/v1/namespaces/default/configmaps/settings",
                R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"settings"},"data":{"a":"3"}})", "dryRun=All").status_code == 200);
    assert(call(h, HttpMethod::Delete, "/api/v1/namespaces/default/configmaps/settings", "", "dryRun=All").status_code == 200);
    // kubectl delete --dry-run=server puts it in DeleteOptions
    assert(call(h, HttpMethod::Delete, "/api/v1/namespaces/default/configmaps/settings",
                R"({"kind":"DeleteOptions","apiVersion":"v1","dryRun":["All"]})").status_code == 200);
    std::string after;
    assert(store->get("/registry/configmaps/default/settings", after).ok());
    assert(after == before);
    std::cout << "[PASS] test_dry_run_stores_nothing" << std::endl;
}

static void test_list_snapshot() {
    auto store = ram_store();
    RouteHandler h(*store);
    WatchHubOptions opts;
    opts.replay_ring = 16;
    opts.poll_interval_ms = 5;
    WatchHub hub(*store, opts);
    assert(hub.start());
    h.set_watch_hub(&hub);
    const std::string uri = "/api/v1/namespaces/default/configmaps";
    const std::string root = "/registry/configmaps/default/";
    auto put = [&](const std::string& name, const std::string& color) {
        const auto raw = R"({"metadata":{"namespace":"default","name":")" + name +
            R"(","labels":{"color":")" + color + R"("}}})";
        assert(store->put(root + name, raw, true).ok());
    };
    const std::string filtered = "labelSelector=color%3Dred";
    auto get = [&](const std::string& query) { return call(h, HttpMethod::Get, uri, "", query); };
    for (const auto* name : {"d", "e", "b", "c", "a"}) put(name, "red");
    put("f", "blue");
    const auto first = parse(get(filtered + "&limit=2").body);
    const auto rv = first.get("metadata")->get_string("resourceVersion");
    const auto token = first.get("metadata")->get_string("continue");
    assert(!token.empty() && first.get("metadata")->get_int("remainingItemCount") == 3);
    assert(first.get("items")->items()[0].get("metadata")->get_string("name") == "a");
    assert(first.get("items")->items()[1].get("metadata")->get_string("name") == "b");
    assert(get("continue=" + token).status_code == 400);
    assert(call(h, HttpMethod::Get, "/api/v1/namespaces/other/configmaps", "", filtered + "&continue=" + token).status_code == 400);
    assert(get(filtered + "&continue=" + token + "&resourceVersion=" + rv).status_code == 400);
    put("c", "blue");
    put("c", "green");
    put("f", "red");
    assert(store->remove(root + "d").ok());
    put("d", "blue");
    put("bb", "red");
    auto resume = [&](const std::string& next) {
        auto r = get(filtered + "&limit=2&continue=" + next);
        assert(r.status_code == 200);
        auto page = parse(r.body);
        assert(page.get("metadata")->get_string("resourceVersion") == rv);
        return page;
    };
    auto second = resume(token);
    assert(second.get("metadata")->get_int("remainingItemCount") == 1);
    const auto& items = second.get("items")->items();
    assert(items.size() == 2);
    assert(items[0].get("metadata")->get_string("name") == "c");
    assert(items[1].get("metadata")->get_string("name") == "d");
    for (const auto& obj : items) assert(obj.get("metadata")->get("labels")->get_string("color") == "red");
    // Even an empty current namespace has a well-defined snapshot.
    for (const auto* name : {"a", "b", "bb", "c", "d", "e", "f"}) assert(store->remove(root + name).ok());
    auto last = resume(second.get("metadata")->get_string("continue"));
    assert(last.get("items")->items().size() == 1);
    assert(last.get("items")->items()[0].get("metadata")->get_string("name") == "e");
    assert(!last.get("metadata")->get("continue"));
    const std::string exact = "resourceVersionMatch=Exact&resourceVersion=" + rv;
    assert(parse(get(exact).body).get("items")->items().size() == 6);
    assert(parse(get("limit=10&resourceVersion=" + rv).body).get("items")->items().size() == 6);
    assert(parse(get("resourceVersionMatch=NotOlderThan&resourceVersion=" + rv).body).get("items")->items().empty());
    for (auto q : {"limit=-2", "resourceVersion=-3", "resourceVersion=18446744073709551616",
                   "resourceVersionMatch=Unknown&resourceVersion=1", "resourceVersionMatch=Exact&resourceVersion=0",
                   "resourceVersionMatch=NotOlderThan"}) assert(get(q).status_code == 400);
    assert(get("resourceVersion=18446744073709551615").status_code == 504);
    for (int i = 0; i < 17; ++i) put("x", std::to_string(i));
    assert(get(exact).status_code == 410);
    assert(get(filtered + "&continue=" + token).status_code == 410);
    assert(parse(get("limit=2").body).get("items")->items().size() == 1);
    h.set_watch_hub(nullptr);
    hub.stop();
}

static void test_list_pagination() {
    std::cout << "[RUN] test_list_pagination" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    for (int i = 0; i < 7; ++i) {
        std::string cm = R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"cm-)" + std::to_string(i) + R"("}})";
        assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", cm).status_code == 201);
    }
    std::vector<std::string> names;
    std::string cont;
    int pages = 0;
    do {
        HttpResponse r = call(h, HttpMethod::Get, "/api/v1/namespaces/default/configmaps", "",
                              "limit=3" + (cont.empty() ? std::string() : "&continue=" + cont));
        assert(r.status_code == 200);
        models::JsonValue list = parse(r.body);
        const models::JsonValue* items = list.get("items");
        assert(items->items().size() <= 3);
        for (const auto& it : items->items()) names.push_back(it.get("metadata")->get_string("name", ""));
        cont = list.get("metadata")->get_string("continue", "");
        if (!cont.empty()) assert(list.get("metadata")->get_int("remainingItemCount", 0) == 7 - static_cast<int64_t>(names.size()));
        ++pages;
    } while (!cont.empty() && pages < 10);
    assert(pages == 3);
    assert(names.size() == 7);
    for (size_t i = 1; i < names.size(); ++i) assert(names[i - 1] < names[i]);
    // A limit above the size returns everything without a token
    HttpResponse all = call(h, HttpMethod::Get, "/api/v1/namespaces/default/configmaps", "", "limit=500");
    assert(parse(all.body).get("metadata")->get_string("continue", "").empty());
    assert(call(h, HttpMethod::Get, "/api/v1/namespaces/default/configmaps", "", "limit=2&continue=%%%").status_code == 400);
    // Tables carry the token too (kubectl get --chunk-size)
    HttpResponse table = call(h, HttpMethod::Get, "/api/v1/namespaces/default/configmaps", "", "limit=2", "", "application/json", true);
    assert(table.body.find("\"kind\":\"Table\"") != std::string::npos && table.body.find("\"continue\":\"") != std::string::npos);
    std::cout << "[PASS] test_list_pagination" << std::endl;
}

static void test_patch_media_types() {
    std::cout << "[RUN] test_patch_media_types" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap).status_code == 201);
    HttpResponse ssa = call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", kConfigMap,
                            "fieldManager=kubectl&force=false", "", "application/apply-patch+yaml");
    assert(ssa.status_code == 200);
    assert(parse(ssa.body).get("metadata")->get("managedFields")->items().front().get_string("operation") == "Apply");
    assert(call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", kConfigMap,
                "fieldManager=kubectl", "", "application/apply-patch+cbor").status_code == 415);
    assert(call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", R"([{"op":"remove","path":"/data"}])", "", "",
                "application/json-patch+json").status_code == 200);
    assert(call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", R"({"data":{"b":"2"}})", "", "",
                "application/strategic-merge-patch+json").status_code == 200);
    std::cout << "[PASS] test_patch_media_types" << std::endl;
}

static HttpResponse jpatch_call(RouteHandler& h, const std::string& path, const std::string& ops, const std::string& query = "") {
    return call(h, HttpMethod::Patch, path, ops, query, "", "application/json-patch+json");
}

static void test_json_patch() {
    std::cout << "[RUN] test_json_patch" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    const char* pod = R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":"p","labels":{"app":"web"}},"spec":{"containers":[{"name":"c","image":"wasm://x"}]}})";
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/pods", pod).status_code == 201);
    const std::string pod_path = "/api/v1/namespaces/default/pods/p";

    // kubectl patch --type json: labels added, replaced and removed, an annotation key with a slash
    HttpResponse r = jpatch_call(h, pod_path,
        R"([{"op":"add","path":"/metadata/labels/tier","value":"front"},{"op":"replace","path":"/metadata/labels/app","value":"api"},)"
        R"({"op":"add","path":"/metadata/annotations","value":{"example.io/owner":"a"}},)"
        R"({"op":"add","path":"/metadata/annotations/example.io~1note","value":"b"}])");
    assert(r.status_code == 200);
    models::JsonValue meta = parse(r.body);
    assert(meta.get("metadata")->get("labels")->get_string("app", "") == "api");
    assert(meta.get("metadata")->get("labels")->get_string("tier", "") == "front");
    assert(meta.get("metadata")->get("annotations")->get_string("example.io/note", "") == "b");
    // identity and the rest of the object survive
    assert(!meta.get("metadata")->get_string("uid", "").empty() && meta.get("metadata")->get_string("name", "") == "p");
    assert(meta.get("spec")->get("containers")->items().size() == 1);

    // A failing test leaves the stored object untouched, and answers 422 Invalid
    std::string before, after;
    store->get("/registry/pods/default/p", before);
    const uint64_t version = store->current_version();
    HttpResponse failed = jpatch_call(h, pod_path,
        R"([{"op":"remove","path":"/metadata/labels/tier"},{"op":"test","path":"/metadata/labels/app","value":"db"}])");
    assert(failed.status_code == 422);
    models::JsonValue status = parse(failed.body);
    assert(status.get_string("kind", "") == "Status" && status.get_string("reason", "") == "Invalid" && status.get_int("code", 0) == 422);
    assert(status.get_string("message", "").find("/metadata/labels/app") != std::string::npos);
    store->get("/registry/pods/default/p", after);
    assert(after == before && store->current_version() == version);
    // A test that holds lets the rest apply (the optimistic-concurrency idiom)
    models::JsonValue stored = parse(before);
    const std::string rv = stored.get("metadata")->get_string("resourceVersion", "");
    assert(!rv.empty());
    assert(jpatch_call(h, pod_path, R"([{"op":"test","path":"/metadata/resourceVersion","value":")" + rv +
                                    R"("},{"op":"remove","path":"/metadata/labels/tier"}])").status_code == 200);
    assert(jpatch_call(h, pod_path, R"([{"op":"test","path":"/metadata/resourceVersion","value":")" + rv +
                                    R"("},{"op":"remove","path":"/metadata/labels/app"}])").status_code == 422);
    // Malformed: not an array, not JSON, a missing path, a missing pod
    assert(jpatch_call(h, pod_path, R"({"op":"remove","path":"/metadata/labels"})").status_code == 400);
    assert(jpatch_call(h, pod_path, "[{").status_code == 400);
    assert(jpatch_call(h, pod_path, R"([{"op":"remove","path":"/spec/nothing"}])").status_code == 422);
    assert(jpatch_call(h, "/api/v1/namespaces/default/pods/none", R"([{"op":"remove","path":"/metadata/labels"}])").status_code == 404);
    // dryRun answers with the result and stores nothing
    store->get("/registry/pods/default/p", before);
    HttpResponse dry = jpatch_call(h, pod_path, R"([{"op":"add","path":"/metadata/labels/dry","value":"1"}])", "dryRun=All");
    assert(dry.status_code == 200 && dry.body.find("\"dry\":\"1\"") != std::string::npos);
    store->get("/registry/pods/default/p", after);
    assert(after == before);

    // Deployment: replicas on the object and on the scale subresource
    const char* dep = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"web"},
        "spec":{"replicas":2,"selector":{"matchLabels":{"app":"web"}},"template":{"metadata":{"labels":{"app":"web"}},
        "spec":{"containers":[{"name":"c","image":"wasm://embedded/echo:v1"}]}}}})";
    assert(call(h, HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments", dep).status_code == 201);
    const std::string dep_path = "/apis/apps/v1/namespaces/default/deployments/web";
    HttpResponse d1 = jpatch_call(h, dep_path, R"([{"op":"replace","path":"/spec/replicas","value":4}])");
    assert(d1.status_code == 200);
    models::JsonValue d1doc = parse(d1.body);
    assert(d1doc.get("spec")->get_int("replicas", 0) == 4 && d1doc.get("metadata")->get_int("generation", 0) == 2);
    HttpResponse d2 = jpatch_call(h, dep_path + "/scale", R"([{"op":"test","path":"/spec/replicas","value":4},{"op":"replace","path":"/spec/replicas","value":6}])");
    assert(d2.status_code == 200);
    models::JsonValue scale = parse(d2.body);
    assert(scale.get_string("kind", "") == "Scale" && scale.get("spec")->get_int("replicas", 0) == 6);
    std::string dstored;
    store->get("/registry/deployments/default/web", dstored);
    assert(parse(dstored).get("spec")->get_int("replicas", 0) == 6);
    // A failing test on the scale subresource changes nothing
    assert(jpatch_call(h, dep_path + "/scale", R"([{"op":"test","path":"/spec/replicas","value":1},{"op":"replace","path":"/spec/replicas","value":9}])").status_code == 422);
    store->get("/registry/deployments/default/web", dstored);
    assert(parse(dstored).get("spec")->get_int("replicas", 0) == 6);
    // replicas must remain on the Scale object, and only the Scale's fields are there
    assert(jpatch_call(h, dep_path + "/scale", R"([{"op":"remove","path":"/spec/replicas"}])").status_code == 422);
    assert(jpatch_call(h, dep_path + "/scale", R"([{"op":"replace","path":"/spec/nothing","value":1}])").status_code == 422);
    // A failing test on the main resource
    assert(jpatch_call(h, dep_path, R"([{"op":"test","path":"/spec/replicas","value":1},{"op":"replace","path":"/spec/replicas","value":9}])").status_code == 422);
    store->get("/registry/deployments/default/web", dstored);
    assert(parse(dstored).get("spec")->get_int("replicas", 0) == 6);

    // Generic kinds, and status subresources
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", kConfigMap).status_code == 201);
    HttpResponse cm = jpatch_call(h, "/api/v1/namespaces/default/configmaps/settings",
                                  R"([{"op":"add","path":"/data/b","value":"2"},{"op":"remove","path":"/data/a"}])");
    assert(cm.status_code == 200 && parse(cm.body).get("data")->get_string("b", "") == "2" && !parse(cm.body).get("data")->get("a"));
    assert(jpatch_call(h, "/api/v1/namespaces/default/configmaps/settings", R"([{"op":"test","path":"/data/b","value":"3"}])").status_code == 422);
    assert(jpatch_call(h, pod_path + "/status", R"([{"op":"add","path":"/status","value":{"phase":"Running"}}])").status_code == 200);
    std::string pod_json;
    store->get("/registry/pods/default/p", pod_json);
    assert(parse(pod_json).get("status")->get_string("phase", "") == "Running");
    HttpResponse ssa = call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/settings", kConfigMap, "", "", "application/apply-patch+yaml");
    assert(ssa.status_code == 400 && ssa.body.find("fieldManager") != std::string::npos);
    std::cout << "[PASS] test_json_patch" << std::endl;
}

static void test_pod_status_ownership() {
    auto store = ram_store();
    RouteHandler h(*store);
    const std::string pods = "/api/v1/namespaces/default/pods";
    const std::string path = pods + "/probe";
    const auto pod = R"({"metadata":{"name":"probe","labels":{"app":"monitor"}},
        "spec":{"containers":[{"name":"app","image":"wasm://embedded/echo"}]},
        "status":{"phase":"Running","conditions":[{"type":"Ready","status":"True"}]}})";
    auto added = call(h, HttpMethod::Post, pods, pod);
    assert(added.status_code == 201);
    assert(parse(added.body).get("status")->get_string("phase") == "Pending");
    assert(!parse(added.body).get("status")->get("conditions"));
    auto report = [&](const std::string& body) {
        return call(h, HttpMethod::Patch, path + "/status", body, "", "", "application/merge-patch+json");
    };
    const auto running = R"({"status":{"phase":"Running","conditions":[{"type":"Ready","status":"True"}]}})";
    const auto readiness = [&](const HttpResponse& reply) {
        assert(reply.status_code == 200);
        return parse(reply.body).get("status")->get("conditions")->items().at(0);
    };
    const auto since = readiness(report(running)).get_string("lastTransitionTime");
    uint64_t ms = 0;
    assert(models::parse_rfc3339(since, ms));
    // A repeat after a lost response must preserve the start of the window.
    assert(readiness(report(running)).get_string("lastTransitionTime") == since);
    assert(report(R"({"metadata":{"labels":{"app":"other"}}})").status_code == 422);
    assert(report(R"({"metadata":{"ownerReferences":[]}})").status_code == 422);
    assert(report(R"({"metadata":{"annotations":{"kube32.io/needs":"speaker"}}})").status_code == 200);
    assert(jpatch_call(h, path + "/status", R"([{"op":"move","from":"/spec","path":"/status/x"}])").status_code == 422);
    auto failed = readiness(report(R"({"status":{"conditions":[{"type":"Ready","status":"False"}]}})"));
    assert(failed.get_string("status") == "False");
    // Re-apply an exported object with stale status. Neither update path
    // may put this Pod back in Service traffic.
    assert(readiness(call(h, HttpMethod::Put, path, pod)).get_string("status") == "False");
    assert(readiness(call(h, HttpMethod::Patch, path, running, "", "", "application/merge-patch+json"))
               .get_string("status") == "False");
    assert(readiness(jpatch_call(h, path, R"([{"op":"remove","path":"/status"}])")).get_string("status") == "False");
}

static void test_events_v1_strict_fields() {
    std::cout << "[RUN] test_events_v1_strict_fields" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    const std::string ev = R"({"apiVersion":"events.k8s.io/v1","kind":"Event","metadata":{"name":"e1","namespace":"default"},
        "regarding":{"kind":"Pod","name":"web","namespace":"default"},"note":"pulled","reason":"Pulled","type":"Normal",
        "action":"Pull","reportingController":"kubelet","reportingInstance":"node-a","eventTime":"2026-10-28T10:00:00.000000Z"})";
    HttpResponse r = call(h, HttpMethod::Post, "/apis/events.k8s.io/v1/namespaces/default/events", ev, "fieldValidation=Strict");
    assert(r.status_code == 201);
    models::JsonValue back = parse(r.body);
    assert(back.get_string("note", "") == "pulled" && back.get_string("action", "") == "Pull");
    assert(back.get("regarding")->get_string("name", "") == "web");
    std::string bad = ev;
    bad.insert(bad.size() - 1, R"(,"bogus":1)");
    HttpResponse rej = call(h, HttpMethod::Post, "/apis/events.k8s.io/v1/namespaces/default/events", bad, "fieldValidation=Strict");
    assert(rej.status_code == 400 && rej.body.find("bogus") != std::string::npos);
    // core/v1 Events keep their own field set
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/events", ev, "fieldValidation=Strict").status_code == 400);
    std::cout << "[PASS] test_events_v1_strict_fields" << std::endl;
}

static void test_endpoints_from_services() {
    std::cout << "[RUN] test_endpoints_from_services" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/services",
                R"({"apiVersion":"v1","kind":"Service","metadata":{"name":"web","labels":{"tier":"front"}},
                    "spec":{"selector":{"app":"web"},"ports":[{"name":"http","port":80,"targetPort":"http"}]}})").status_code == 201);
    store->put("/registry/pods/default/web-1", R"({"kind":"Pod","metadata":{"name":"web-1","namespace":"default","uid":"u1","labels":{"app":"web"}},
        "spec":{"nodeName":"node-a","containers":[{"name":"c","ports":[{"name":"http","containerPort":8080}]}]},
        "status":{"phase":"Running","podIP":"10.0.0.5","conditions":[{"type":"Ready","status":"True"}]}})", false);
    store->put("/registry/pods/default/web-2", R"({"kind":"Pod","metadata":{"name":"web-2","namespace":"default","labels":{"app":"web"}},
        "spec":{"nodeName":"node-b","containers":[{"name":"c","ports":[{"name":"http","containerPort":8080}]}]},
        "status":{"phase":"Pending","podIP":"10.0.0.6"}})", false);
    store->put("/registry/pods/default/other", R"({"kind":"Pod","metadata":{"name":"other","namespace":"default","labels":{"app":"db"}},
        "spec":{"containers":[{"name":"c"}]},"status":{"phase":"Running","podIP":"10.0.0.7"}})", false);

    HttpResponse ep = call(h, HttpMethod::Get, "/api/v1/namespaces/default/endpoints/web");
    assert(ep.status_code == 200);
    models::JsonValue e = parse(ep.body);
    const models::JsonValue& sub = e.get("subsets")->items().at(0);
    assert(sub.get("addresses")->items().size() == 1 && sub.get("addresses")->items()[0].get_string("ip", "") == "10.0.0.5");
    assert(sub.get("addresses")->items()[0].get("targetRef")->get_string("name", "") == "web-1");
    assert(sub.get("notReadyAddresses")->items().size() == 1);
    assert(sub.get("ports")->items()[0].get_int("port", 0) == 8080);
    assert(e.get("metadata")->get("labels")->get_string("tier", "") == "front");
    assert(call(h, HttpMethod::Get, "/api/v1/namespaces/default/endpoints/nothing").status_code == 404);
    assert(call(h, HttpMethod::Delete, "/api/v1/namespaces/default/endpoints/web").status_code == 405);

    HttpResponse slices = call(h, HttpMethod::Get, "/apis/discovery.k8s.io/v1/namespaces/default/endpointslices", "",
                               "labelSelector=kubernetes.io%2Fservice-name%3Dweb");
    assert(slices.status_code == 200);
    models::JsonValue sl = parse(slices.body);
    assert(sl.get_string("kind", "") == "EndpointSliceList" && sl.get("items")->items().size() == 1);
    const models::JsonValue& slice = sl.get("items")->items()[0];
    assert(slice.get_string("addressType", "") == "IPv4" && slice.get("endpoints")->items().size() == 2);
    assert(slice.get("ports")->items()[0].get_int("port", 0) == 8080);

    HttpResponse table = call(h, HttpMethod::Get, "/api/v1/namespaces/default/endpoints", "", "", "", "application/json", true);
    assert(table.body.find("\"kind\":\"Table\"") != std::string::npos && table.body.find("10.0.0.5:8080") != std::string::npos);
    assert(call(h, HttpMethod::Get, "/api/v1").body.find("\"name\":\"endpoints\"") != std::string::npos);
    assert(call(h, HttpMethod::Get, "/apis").body.find("discovery.k8s.io") != std::string::npos);
    std::cout << "[PASS] test_endpoints_from_services" << std::endl;
}

// Every pod is reached through its node's pod HTTP server: an endpoint has
// the port the node reports, whatever the targetPort resolves to. Pods on a
// board (pod port 7000) and on a kube32-sim node (17000) land in separate
// subsets; a pod on a node that reports no port keeps its target port.
static void test_endpoints_at_node_pod_ports() {
    std::cout << "[RUN] test_endpoints_at_node_pod_ports" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/services",
                R"({"apiVersion":"v1","kind":"Service","metadata":{"name":"room"},
                    "spec":{"selector":{"app":"room"},"ports":[{"name":"http","port":80,"targetPort":"http"}]}})").status_code == 201);
    auto node = [&](const char* name, int port) {
        const std::string ep = port ? R"(,"daemonEndpoints":{"kubeletEndpoint":{"Port":)" + std::to_string(port) + "}}" : "";
        store->put(std::string("/registry/nodes/") + name, std::string(R"({"kind":"Node","metadata":{"name":")") + name +
                   R"("},"status":{"conditions":[{"type":"Ready","status":"True"}])" + ep + "}}", false);
    };
    node("board", 7000);
    node("laptop", 17000);
    node("old", 0);
    auto pod = [&](const char* name, const char* node_name, const char* ip) {
        store->put(std::string("/registry/pods/default/") + name, std::string(R"({"kind":"Pod","metadata":{"name":")") + name +
                   R"(","namespace":"default","labels":{"app":"room"}},"spec":{"nodeName":")" + node_name +
                   R"(","containers":[{"name":"c","ports":[{"name":"http","containerPort":7000}]}]},"status":{"phase":"Running","podIP":")" + ip +
                   R"(","conditions":[{"type":"Ready","status":"True"}]}})", false);
    };
    pod("room-board", "board", "10.0.0.5");
    pod("room-laptop", "laptop", "10.0.0.9");
    pod("room-old", "old", "10.0.0.7");

    models::JsonValue e = parse(call(h, HttpMethod::Get, "/api/v1/namespaces/default/endpoints/room").body);
    const auto& subsets = e.get("subsets")->items();
    assert(subsets.size() == 2);
    std::map<int64_t, std::vector<std::string>> by_port;
    for (const auto& sub : subsets) {
        const auto& ports = sub.get("ports")->items();
        assert(ports.size() == 1 && ports[0].get_string("name", "") == "http");
        for (const auto& a : sub.get("addresses")->items()) by_port[ports[0].get_int("port", 0)].push_back(a.get_string("ip", ""));
    }
    assert(by_port[7000] == (std::vector<std::string>{"10.0.0.5", "10.0.0.7"}));
    assert(by_port[17000] == (std::vector<std::string>{"10.0.0.9"}));

    models::JsonValue sl = parse(call(h, HttpMethod::Get, "/apis/discovery.k8s.io/v1/namespaces/default/endpointslices", "",
                                      "labelSelector=kubernetes.io%2Fservice-name%3Droom").body);
    const auto& slices = sl.get("items")->items();
    assert(slices.size() == 2);
    std::set<int64_t> slice_ports;
    for (const auto& s : slices) slice_ports.insert(s.get("ports")->items()[0].get_int("port", 0));
    assert(slice_ports == (std::set<int64_t>{7000, 17000}));
    std::cout << "[PASS] test_endpoints_at_node_pod_ports" << std::endl;
}

static void test_generation_and_deployment_conditions() {
    std::cout << "[RUN] test_generation_and_deployment_conditions" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    const char* dep = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"web"},
        "spec":{"replicas":2,"selector":{"matchLabels":{"app":"web"}},"template":{"metadata":{"labels":{"app":"web"}},
        "spec":{"containers":[{"name":"c","image":"wasm://embedded/echo:v1"}]}}}})";
    HttpResponse created = call(h, HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments", dep);
    assert(created.status_code == 201 && parse(created.body).get("metadata")->get_int("generation", 0) == 1);

    controller::DeploymentController dc(*store, nullptr);
    dc.reconcile();
    std::string stored;
    store->get("/registry/deployments/default/web", stored);
    models::JsonValue d = parse(stored);
    assert(stored.find("ReplicaSet \"") == std::string::npos);
    const models::JsonValue* conds = d.get("status")->get("conditions");
    bool saw_available = false;
    for (const auto& c : conds->items()) {
        if (c.get_string("type", "") == "Available") {
            saw_available = true;
            assert(c.get_string("status", "") == "False" && c.get_string("reason", "") == "MinimumReplicasUnavailable");
        }
        if (c.get_string("type", "") == "Progressing") assert(c.get_string("reason", "") != "NewReplicaSetAvailable");
    }
    assert(saw_available);

    // Pods become ready: the rollout is complete
    std::vector<std::string> pods, keys;
    store->list_extended("/registry/pods/", pods, &keys);
    assert(pods.size() == 2);
    for (size_t i = 0; i < pods.size(); ++i) {
        models::JsonValue p = parse(pods[i]);
        models::JsonValue st = parse(R"({"phase":"Running","conditions":[{"type":"Ready","status":"True"}]})");
        p.set("status", st);
        store->put(keys[i], p.to_string(), true);
    }
    dc.reconcile();
    store->get("/registry/deployments/default/web", stored);
    assert(stored.find("\"reason\":\"MinimumReplicasAvailable\"") != std::string::npos);
    assert(stored.find("\"reason\":\"NewReplicaSetAvailable\"") != std::string::npos);
    assert(stored.find("\"observedGeneration\":1") != std::string::npos);

    // Changing clients can reorder fields at every depth. Neither the
    // generation nor the hash input for existing replicas may change.
    auto ordered = call(h, HttpMethod::Put, "/apis/apps/v1/namespaces/default/deployments/web",
        R"({"metadata":{"name":"web"},"spec":{"template":{"spec":{"containers":[{"image":"wasm://embedded/echo:v1","name":"c"}]},
        "metadata":{"labels":{"app":"web"}}},"selector":{"matchLabels":{"app":"web"}},"replicas":2}})");
    assert(ordered.status_code == 200);
    auto same = parse(ordered.body);
    assert(same.get("metadata")->get_int("generation") == 1);
    assert(same.get("spec")->get("template")->to_string() == d.get("spec")->get("template")->to_string());

    // Spec changes move generation; metadata-only changes and status do not
    HttpResponse p1 = call(h, HttpMethod::Patch, "/apis/apps/v1/namespaces/default/deployments/web", R"({"spec":{"replicas":3}})");
    assert(parse(p1.body).get("metadata")->get_int("generation", 0) == 2);
    HttpResponse p2 = call(h, HttpMethod::Patch, "/apis/apps/v1/namespaces/default/deployments/web", R"({"metadata":{"labels":{"x":"y"}}})");
    assert(parse(p2.body).get("metadata")->get_int("generation", 0) == 2);
    HttpResponse put = call(h, HttpMethod::Put, "/apis/apps/v1/namespaces/default/deployments/web",
                            R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"web"},
        "spec":{"replicas":3,"selector":{"matchLabels":{"app":"web"}},"template":{"metadata":{"labels":{"app":"web"}},
        "spec":{"containers":[{"name":"c","image":"wasm://embedded/echo:v2"}]}}}})");
    models::JsonValue pd = parse(put.body);
    assert(pd.get("metadata")->get_int("generation", 0) == 3);
    assert(!pd.get("metadata")->get_string("uid", "").empty());
    assert(pd.get("status") && pd.get("status")->get("conditions"));   // kept across a PUT without status
    std::cout << "[PASS] test_generation_and_deployment_conditions" << std::endl;
}

static void test_lease_renew_time() {
    std::cout << "[RUN] test_lease_renew_time" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    HttpResponse r = call(h, HttpMethod::Put, "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/node-a",
                          R"({"apiVersion":"coordination.k8s.io/v1","kind":"Lease","metadata":{"name":"node-a"},
                              "spec":{"holderIdentity":"node-a","leaseDurationSeconds":15}})");
    assert(r.status_code == 200);
    std::string renew = parse(r.body).get("spec")->get_string("renewTime", "");
    assert(renew.size() == 27 && renew.back() == 'Z' && renew[19] == '.');   // MicroTime, stamped on arrival
    assert(call(h, HttpMethod::Patch, "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/none", "{}").status_code == 404);

    std::cout << "[PASS] test_lease_renew_time" << std::endl;
}

// Objects created before the clock is set get the time they were created,
// counted back on the uptime clock; an Event its last update. Objects of an
// earlier boot, and those past the note limit, stay without a time.
static void test_timestamp_backfill() {
    std::cout << "[RUN] test_timestamp_backfill" << std::endl;
    auto store = ram_store();
    store->put("/registry/configmaps/default/old", R"({"kind":"ConfigMap","metadata":{"name":"old","namespace":"default"}})", false);
    uint64_t unix_now = 0, up = 10000;
    TimestampBackfill backfill(*store, 3, [&] { return unix_now; }, [&] { return up; });
    store->put("/registry/configmaps/default/early", R"({"kind":"ConfigMap","metadata":{"name":"early","namespace":"default"}})", false);
    up = 70000;
    const std::string event = R"({"kind":"Event","metadata":{"name":"early.1","namespace":"default"},"reason":"X","count":1})";
    store->put_extended("/registry/events/default/early.1", event, false, false);
    up = 100000;
    store->put_extended("/registry/events/default/early.1", event, true, false);   // seen again: count, lastTimestamp
    store->put("/registry/configmaps/default/third", R"({"kind":"ConfigMap","metadata":{"name":"third","namespace":"default"}})", false);
    store->put("/registry/configmaps/default/fourth", R"({"kind":"ConfigMap","metadata":{"name":"fourth","namespace":"default"}})", false);
    assert(backfill.pending() == 3);
    assert(backfill.run() == 0);   // no clock yet

    unix_now = 1793620800000ULL;   // 2026-11-02T12:00:00Z
    up = 130000;
    store->remove("/registry/configmaps/default/third");   // deleted: nothing to stamp
    assert(backfill.run() == 2);
    assert(backfill.pending() == 0);
    std::string json;
    store->get("/registry/configmaps/default/early", json);
    assert(parse(json).get("metadata")->get_string("creationTimestamp", "") == "2026-11-02T11:58:00Z");
    store->get("/registry/events/default/early.1", json);
    const models::JsonValue ev = parse(json);
    assert(ev.get("metadata")->get_string("creationTimestamp", "") == "2026-11-02T11:59:00Z");
    assert(ev.get_string("firstTimestamp", "") == "2026-11-02T11:59:00Z");
    assert(ev.get_string("lastTimestamp", "") == "2026-11-02T11:59:30Z");
    for (const char* key : {"/registry/configmaps/default/old", "/registry/configmaps/default/fourth"}) {
        store->get(key, json);
        assert(json.find("creationTimestamp") == std::string::npos);
    }
    assert(backfill.run() == 0);

    // The board is disconnected again. The old object predates this
    // observer. Only its deletion, not its creation, has a known uptime.
    unix_now = 0;
    up = 145000;
    const std::string old = "/registry/configmaps/default/old";
    const std::string fresh = "/registry/pods/default/live";
    auto dying = parse(R"({"metadata":{"name":"live"},"spec":{"nodeName":"worker"}})");
    assert(store->put(fresh, dying.to_string(), false).ok());
    up = 150000;
    models::mark_deleting(*dying.get_mut("metadata"), 9, "");
    assert(models::deleting(dying.get("metadata")) && !dying.get("metadata")->get("deletionTimestamp"));
    assert(store->put(fresh, dying.to_string(), true).ok());
    assert(store->put(old, R"({"metadata":{"name":"old","deletionGracePeriodSeconds":0}})", true).ok());
    up = 165000;
    dying.set("status", parse(R"({"phase":"Running"})"));
    assert(store->put(fresh, dying.to_string(), true).ok());
    unix_now = 1793620800000ULL;
    up = 180000;
    assert(backfill.run() == 2);
    assert(store->get(old, json).ok());
    auto restored = parse(json);
    assert(!restored.get("metadata")->get("creationTimestamp"));
    assert(restored.get("metadata")->get_string("deletionTimestamp") == "2026-11-02T11:59:30Z");
    assert(store->get(fresh, json).ok());
    auto current = parse(json);
    assert(current.get("metadata")->get_string("creationTimestamp") == "2026-11-02T11:59:25Z");
    assert(current.get("metadata")->get_string("deletionTimestamp") == "2026-11-02T11:59:30Z");
    assert(current.get("metadata")->get_int("deletionGracePeriodSeconds") == 9);
    assert(backfill.run() == 0 && !backfill.pending());
    std::cout << "[PASS] test_timestamp_backfill" << std::endl;
}

// Creates are refused once the journal is full; the API says so instead of
// answering 201 for an object that was never stored.
static void test_full_store_refuses_creates() {
    std::cout << "[RUN] test_full_store_refuses_creates" << std::endl;
    storage::RamFlashRegion flash(40 * 4096);
    storage::StoreOptions o;
    o.enable_flash_persistence = true;
    o.flash_region = &flash;
    o.flush_delay_ms = 0;
    o.max_value_size_bytes = 4096;
    auto store = storage::create_radix_store(o);
    assert(store->recover().ok());
    RouteHandler h(*store);
    const std::string pad(2500, 'x');
    int status = 0;
    for (int i = 0; i < 200; ++i) {
        std::string cm = R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"fill-)" + std::to_string(i) + R"("},"data":{"x":")" + pad + R"("}})";
        status = call(h, HttpMethod::Post, "/api/v1/namespaces/default/configmaps", cm).status_code;
        store->flush(false);
        if (status != 201) break;
    }
    assert(status == 500);
    HttpResponse pod = call(h, HttpMethod::Post, "/api/v1/namespaces/default/pods",
                            R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":"late"},"spec":{"containers":[{"name":"c","image":"wasm://x","env":[{"name":"P","value":")" + pad + R"("}]}]}})");
    assert(pod.status_code == 500 && pod.body.find("object store is full") != std::string::npos);
    std::string out;
    assert(!store->get("/registry/pods/default/late", out).ok());
    HttpResponse dep = call(h, HttpMethod::Post, "/apis/apps/v1/namespaces/default/deployments",
                            R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"late","annotations":{"a":")" + pad + R"("}},
                                "spec":{"replicas":1,"template":{"spec":{"containers":[{"name":"c","image":"wasm://x"}]}}}})");
    assert(dep.status_code == 500);
    assert(!store->get("/registry/deployments/default/late", out).ok());
    // Every kind, not only pods and deployments
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces/default/services",
                R"({"apiVersion":"v1","kind":"Service","metadata":{"name":"late","annotations":{"a":")" + pad + R"("}},"spec":{"ports":[{"port":80}]}})").status_code == 500);
    assert(call(h, HttpMethod::Post, "/api/v1/namespaces",
                R"({"apiVersion":"v1","kind":"Namespace","metadata":{"name":"late","annotations":{"a":")" + pad + R"("}}})").status_code == 500);
    // An update that grows an object is refused and leaves it as it was;
    // one that shrinks it goes through
    std::string before;
    assert(store->get("/registry/configmaps/default/fill-0", before).ok());
    HttpResponse grow = call(h, HttpMethod::Patch, "/api/v1/namespaces/default/configmaps/fill-0",
                             R"({"data":{"more":")" + pad + R"("}})");
    assert(grow.status_code == 500 && grow.body.find("object store is full") != std::string::npos);
    std::string after;
    assert(store->get("/registry/configmaps/default/fill-0", after).ok() && after == before);
    assert(call(h, HttpMethod::Put, "/api/v1/namespaces/default/configmaps/fill-0",
                R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"fill-0"},"data":{"x":"small"}})").status_code == 200);
    // What the API accepted is exactly what the journal holds
    assert(store->flush(true).ok());
    storage::PersistenceStats ps;
    assert(store->persistence_stats(ps) && ps.write_errors == 0 && ps.pending_keys == 0);
    auto reopened = storage::create_radix_store(o);
    assert(reopened->recover().ok());
    std::vector<std::string> live, recovered;
    store->list("/registry/configmaps/", live);
    reopened->list("/registry/configmaps/", recovered);
    assert(live.size() == recovered.size() && !live.empty());
    std::string small;
    assert(reopened->get("/registry/configmaps/default/fill-0", small).ok() && small.find("\"small\"") != std::string::npos);
    std::cout << "[PASS] test_full_store_refuses_creates" << std::endl;
}

// The Node's conditions through the API: a registration without times gets
// the write's time, a heartbeat (strategic merge) leaves the conditions it
// does not carry in place and moves lastTransitionTime only on a change
static void test_node_condition_times_through_api() {
    std::cout << "[RUN] test_node_condition_times_through_api" << std::endl;
    auto store = ram_store();
    RouteHandler h(*store);
    assert(call(h, HttpMethod::Post, "/api/v1/nodes", R"({"kind":"Node","apiVersion":"v1","metadata":{"name":"n1"},
        "status":{"conditions":[{"type":"Ready","status":"False","reason":"KubeletNotReady"}]}})").status_code == 201);
    std::string json;
    store->get("/registry/nodes/n1", json);
    auto ready = [&](const char* field) {
        store->get("/registry/nodes/n1", json);
        const models::JsonValue node = parse(json);
        for (const auto& c : node.get("status")->get("conditions")->items()) {
            if (c.get_string("type", "") == "Ready") return c.get_string(field, "");
        }
        return std::string();
    };
    const std::string registered = ready("lastTransitionTime");
    assert(!registered.empty() && !ready("lastHeartbeatTime").empty());
    // Another writer's condition, then a heartbeat that does not carry it
    {
        models::JsonValue node = parse(json);
        node.get_mut("status")->get_mut("conditions")->mutable_items().push_back(parse(R"({"type":"NetworkUnavailable","status":"False"})"));
        store->put("/registry/nodes/n1", node.to_string(), true);
    }
    const char* smp = "application/strategic-merge-patch+json";
    assert(call(h, HttpMethod::Patch, "/api/v1/nodes/n1/status",
                R"({"status":{"conditions":[{"type":"Ready","status":"False","reason":"KubeletNotReady"}]}})", "", "", smp).status_code == 200);
    assert(ready("lastTransitionTime") == registered);
    assert(json.find("NetworkUnavailable") != std::string::npos);
    assert(call(h, HttpMethod::Patch, "/api/v1/nodes/n1/status",
                R"({"status":{"conditions":[{"type":"Ready","status":"True","reason":"KubeletReady","lastTransitionTime":"2020-01-01T00:00:00Z"}]}})",
                "", "", smp).status_code == 200);
    const std::string became_ready = ready("lastTransitionTime");
    assert(became_ready >= registered && became_ready != "2020-01-01T00:00:00Z");   // older than the stored time: the change is now
    assert(json.find("NetworkUnavailable") != std::string::npos);
    std::cout << "[PASS] test_node_condition_times_through_api" << std::endl;
}

static void test_unicode_configmap() {
    auto store = ram_store();
    RouteHandler h(*store);
    const std::string maps = "/api/v1/namespaces/default/configmaps";
    const auto doc = R"({"metadata":{"name":"sign","annotations":{"plant.example/site":"\u5409\u9686\u5761 \uD83C\uDDF2\uD83C\uDDFE"}},
        "data":{"label":"Suhu \ud83c\udf21\ufe0f 28\u00b0C","line":"\u0000A","zone":"\ud840\udc00"}})";
    assert(call(h, HttpMethod::Post, maps, doc).status_code == 201);
    const auto get = call(h, HttpMethod::Get, maps + "/sign");
    assert(get.status_code == 200);
    const auto saved = parse(get.body);
    assert(saved.get("metadata")->get("annotations")->get_string("plant.example/site") == "吉隆坡 🇲🇾");
    assert(saved.get("data")->get_string("label") == "Suhu 🌡️ 28°C");
    assert(saved.get("data")->get_string("line") == std::string("\0A", 2));
    assert(saved.get("data")->get_string("zone") == "\xf0\xa0\x80\x80");
    // A client may use either literal UTF-8 or JSON escapes, including
    // in a JSON Patch test against an earlier write.
    assert(jpatch_call(h, maps + "/sign", R"([{"op":"test","path":"/data/label","value":"Suhu 🌡️ 28°C"}])").status_code == 200);
    for (auto escape : {R"(\ud800)", R"(\udfff)", R"(\ud800\uD800)", R"(\ud800\u0041)", R"(\u+041)",
                        R"(\u-001)", R"(\u0x12)", R"(\u 041)", R"(\u0z00)", R"(\u12)"}) {
        const auto patch = std::string(R"({"data":{"label":")") + escape + R"("}})";
        assert(call(h, HttpMethod::Patch, maps + "/sign", patch, {}, {}, "application/merge-patch+json").status_code == 400);
    }
    assert(parse(call(h, HttpMethod::Get, maps + "/sign").body).get("data")->get_string("label") == "Suhu 🌡️ 28°C");
}

static void test_json_int_out_of_range() {
    // A log record's epoch can exceed int64_t; reading it must not be undefined.
    models::JsonValue v;
    std::string err;
    assert(parse_json(R"({"big":18446744073709551615,"neg":-1e30,"ok":9007199254740991,"s":"x"})", v, err));
    assert(v.get_int("big", 0) == INT64_MAX);
    assert(v.get_int("neg", 0) == INT64_MIN);
    assert(v.get_int("ok", 0) == 9007199254740991LL);
    assert(v.get_int("s", 7) == 7);
    assert(v.get_int("missing", 5) == 5);
    const auto large = parse(v.to_string());
    assert(large.get_int("big") == INT64_MAX && large.get_int("neg") == INT64_MIN);
    assert(!parse_json("1e309", v, err));
    assert(!parse_json("1e-999", v, err));
    assert(parse_json("123456.78901234", v, err));
    assert(parse(v.to_string()).number() == v.number());
}

static void test_pod_admission() {
    auto store = ram_store();
    auto scheduler = kube32::scheduler::create_scheduler(*store);
    RouteHandler h(*store, scheduler.get());
    const std::string nodes = "/api/v1/nodes";
    const std::string pods = "/api/v1/namespaces/default/pods";
    const std::string long_name = std::string(55, 'a') + "." + std::string(55, 'b') + "." + std::string(55, 'c');
    const auto node = R"({"metadata":{"name":")" + long_name +
                      R"("},"status":{"conditions":[{"type":"Ready","status":"True"}],"allocatable":{"memory":"32Ki"}}})";
    assert(call(h, HttpMethod::Post, nodes, node).status_code == 201);
    assert(call(h, HttpMethod::Get, nodes + "/" + long_name).status_code == 200);
    auto pod = [](const std::string& name) {
        return R"({"metadata":{"name":")" + name + R"(","uid":"copied","resourceVersion":"999"},"spec":{
            "containers":[{"name":"one","image":"test","resources":{"requests":{"memory":"32Ki"}}}]}})";
    };
    for (const auto* invalid : {"a/b", "..", "a%2Fb", "a b"}) {
        assert(call(h, HttpMethod::Post, pods, pod(invalid)).status_code == 422);
    }
    const auto start = store->current_version();
    for (const auto* invalid : {
            R"({"requests":{"memory":"-12Mi"}})", R"({"requests":{"memory":"240ki"}})",
            R"({"limits":{"memory":0}})", R"({"limits":{"memory":true}})",
            R"({"requests":{"memory":"100Ei"}})", R"({"limits":{"memory":8192},"requests":{"memory":"9Ki"}})",
            R"({"requests":{"esp.io/psram":"1Ki"},"limits":{"esp32.io/psram":"2Ki"}})",
            R"({"requests":{"esp.io/psram":"bogus","esp32.io/psram":"1"}})", R"({"requests":"1Mi"})"}) {
        const std::string body = std::string(R"({"metadata":{"name":"bad"},"spec":{"containers":[{"name":"web","resources":)") +
                                 invalid + "}]}}";
        const auto r = call(h, HttpMethod::Post, pods, body);
        assert(r.status_code == 422 && r.body.find("containers") != std::string::npos);
    }
    assert(store->current_version() == start);
    assert(call(h, HttpMethod::Post, pods, pod("dry"), "dryRun=All").status_code == 201);
    assert(store->current_version() == start);
    const auto created = call(h, HttpMethod::Post, pods, pod(long_name));
    assert(created.status_code == 201);
    auto bound = parse(created.body);
    const auto* metadata = bound.get("metadata");
    assert(metadata->get_string("uid") != "copied" && !metadata->get_string("uid").empty());
    assert(metadata->get_string("resourceVersion") == std::to_string(start + 1));
    assert(bound.get("spec")->get_string("nodeName") == long_name);
    assert(call(h, HttpMethod::Get, pods + "/" + long_name).body == created.body);
    const auto pending = call(h, HttpMethod::Post, pods, pod("next"));
    assert(pending.status_code == 201 && pending.body.find("Insufficient memory") != std::string::npos);
}

static void test_pod_identity_and_delete_preconditions() {
    auto store = ram_store();
    RouteHandler h(*store);
    const std::string collection = "/api/v1/namespaces/default/pods";
    const std::string path = collection + "/worker";
    const std::string manifest = R"({"metadata":{"name":"worker"},"spec":{"nodeName":"a","terminationGracePeriodSeconds":7,"containers":[{"name":"web"}]}})";
    for (auto bad : {"-1", "4294967296", "1.5", "\"7\""}) {
        const auto body = std::string(R"({"metadata":{"name":"worker"},"spec":{"containers":[],"terminationGracePeriodSeconds":)") + bad + "}}";
        assert(call(h, HttpMethod::Post, collection, body).status_code == 422);
    }
    const auto old = call(h, HttpMethod::Post, collection, manifest);
    const auto old_id = parse(old.body).get("metadata")->get_string("uid");
    for (auto query : {"gracePeriodSeconds=-1", "gracePeriodSeconds=1a", "gracePeriodSeconds=4294967296"})
        assert(call(h, HttpMethod::Delete, path, "", query).status_code == 422);
    assert(call(h, HttpMethod::Patch, path, R"({"metadata":{"deletionGracePeriodSeconds":0}})").status_code == 422);
    assert(call(h, HttpMethod::Get, path).body == old.body);
    const auto deleted = call(h, HttpMethod::Delete, path);
    assert(deleted.status_code == 200 && deleted.body.find("deletionTimestamp") != std::string::npos);
    assert(parse(deleted.body).get("metadata")->get_int("deletionGracePeriodSeconds") == 7);
    assert(call(h, HttpMethod::Patch, path, R"({"metadata":{"deletionGracePeriodSeconds":null}})").status_code == 422);
    assert(call(h, HttpMethod::Delete, path).body == deleted.body);
    const std::string finish = R"({"preconditions":{"uid":")" + old_id + R"("}})";
    assert(call(h, HttpMethod::Delete, path, finish, "gracePeriodSeconds=0").status_code == 200);
    const auto created = call(h, HttpMethod::Post, collection, manifest);
    assert(created.status_code == 201);
    const auto current_id = parse(created.body).get("metadata")->get_string("uid");
    assert(current_id != old_id);
    const auto version = store->current_version();
    auto report = [](const std::string& uid) {
        return R"({"metadata":{"uid":")" + uid + R"("},"status":{"phase":"Running"}})";
    };
    // All four requests come from a kubelet or client of the previous Pod.
    assert(call(h, HttpMethod::Put, path, old.body).status_code == 409);
    assert(call(h, HttpMethod::Patch, path + "/status", report(old_id)).status_code == 409);
    assert(call(h, HttpMethod::Delete, path, finish, "gracePeriodSeconds=0").status_code == 409);
    assert(call(h, HttpMethod::Post, path + "/eviction", "{\"deleteOptions\":" + finish + "}").status_code == 409);
    assert(call(h, HttpMethod::Delete, path, "{", "gracePeriodSeconds=0").status_code == 400);
    assert(call(h, HttpMethod::Delete, path + "/status").status_code == 405);
    assert(call(h, HttpMethod::Patch, path + "/status", report(current_id), "nodeName=old-node").status_code == 409);
    assert(call(h, HttpMethod::Patch, path + "/status", R"({"spec":{"nodeName":"b"}})").status_code == 422);
    assert(store->current_version() == version);
    assert(call(h, HttpMethod::Get, path).body == created.body);
    auto updated = call(h, HttpMethod::Patch, path + "/status", report(current_id), "nodeName=a");
    assert(updated.status_code == 200 && updated.body == call(h, HttpMethod::Get, path).body);
    assert(call(h, HttpMethod::Put, path, created.body).status_code == 409);
    const auto stale = R"({"resourceVersion":")" + std::to_string(version) + R"("})";
    assert(call(h, HttpMethod::Patch, path, "{\"metadata\":" + stale + "}").status_code == 409);
    assert(call(h, HttpMethod::Delete, path, "{\"preconditions\":" + stale + "}").status_code == 409);
    assert(call(h, HttpMethod::Get, path).body == updated.body);
    auto current = call(h, HttpMethod::Put, path, updated.body);
    assert(current.status_code == 200 && current.body == call(h, HttpMethod::Get, path).body);
}

static void test_probes_and_metrics() {
    auto store = ram_store();
    RouteHandler h(*store);
    h.set_bearer_token("test-only");
    auto& diag = h.diagnostics();
    diag.check(ReadyCheck::Startup, false);
    assert(call(h, HttpMethod::Get, "/livez").body == "ok");
    assert(call(h, HttpMethod::Get, "/readyz").status_code == 503);
    assert(call(h, HttpMethod::Get, "/readyz/startup").status_code == 503);
    assert(call(h, HttpMethod::Get, "/healthz").status_code == 503);
    assert(call(h, HttpMethod::Get, "/livez/startup").status_code == 404);
    assert(call(h, HttpMethod::Get, "/readyz/unknown").status_code == 404);
    assert(call(h, HttpMethod::Post, "/readyz").status_code == 405);
    auto head = call(h, HttpMethod::Head, "/readyz", "", "verbose");
    assert(head.status_code == 503 && head.body.empty());
    auto verbose = call(h, HttpMethod::Get, "/readyz", "", "verbose");
    assert(verbose.body.find("[-]startup failed") != std::string::npos);
    assert(verbose.body.find("[+]storage ok") != std::string::npos && verbose.body.find("test-only") == std::string::npos);
    diag.check(ReadyCheck::Startup, true);
    diag.tick(50, 19, 3, 0, 4);
    HttpRequest req;
    req.path = "/readyz";
    req.method = HttpMethod::Get;
    assert(diag.probe(req, storage::JournalState::Ready, 30050).body == "ok");
    assert(diag.probe(req, storage::JournalState::Ready, 30051).status_code == 503);
    diag.tick(osal::System::get_uptime_ms(), 20, 4, 1, 5);
    assert(call(h, HttpMethod::Get, "/readyz").status_code == 200);
    HttpServerMetrics http;
    http.record(1250);
    diag.set_http_metrics(&http);
    assert(call(h, HttpMethod::Get, "/metrics").status_code == 401);
    const std::string auth = "Bearer test-only";
    auto stats = call(h, HttpMethod::Get, "/metrics", "", "", auth);
    assert(stats.status_code == 200 && stats.content_type.find("version=0.0.4") != std::string::npos);
    assert(stats.body.find("test-only") == std::string::npos && stats.body.back() == '\n');
    for (const auto* sample : {"kube32_ready 1", "kube32_journal_enabled 0", "kube32_api_requests_total 1",
                               "kube32_api_request_duration_seconds_sum 0.001250",
                               "kube32_controller_passes_total{controller=\"deployments\"} 20"})
        assert(stats.body.find(std::string(sample) + "\n") != std::string::npos);
    assert(call(h, HttpMethod::Head, "/metrics", "", "", auth).body.empty());
    assert(call(h, HttpMethod::Post, "/metrics", "", "", auth).status_code == 405);
    std::cout << "[PASS] readiness, liveness and authenticated metrics" << std::endl;
}

int main() {
    test_pod_admission();
    test_pod_identity_and_delete_preconditions();
    test_probes_and_metrics();
    test_node_condition_times_through_api();
    test_volume_admission();
    test_bearer_token_authentication();
    test_dry_run_stores_nothing();
    test_list_pagination();
    test_list_snapshot();
    test_patch_media_types();
    test_json_patch();
    test_pod_status_ownership();
    test_events_v1_strict_fields();
    test_endpoints_from_services();
    test_endpoints_at_node_pod_ports();
    test_generation_and_deployment_conditions();
    test_lease_renew_time();
    test_timestamp_backfill();
    test_full_store_refuses_creates();
    test_json_int_out_of_range();
    test_unicode_configmap();
    std::cout << "All control plane API tests passed" << std::endl;
    return 0;
}
