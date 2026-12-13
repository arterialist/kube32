// Exercise field ownership through the same request and versioned store
// paths as the firmware. The Python suite also covers actual kubectl.
#include "api_test_cluster.hpp"
#include "models/availability.hpp"

#include <thread>

using namespace kube32;
using namespace kube32::test;

namespace {
const std::string core = "/api/v1/namespaces/default/";
const std::string cm = core + "configmaps/settings";
const std::string deploy = "/apis/apps/v1/namespaces/default/deployments/sensors";
const std::string pod = core + "pods/probe";
const std::string base = R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"settings"}})";

api::HttpResponse apply(Cluster& c, const std::string& path, const std::string& manager,
                        const std::string& body, int expected, const std::string& extra = "") {
    mem::MonotonicArena arena;
    api::HttpRequest req;
    req.method = HttpMethod::Patch;
    req.content_type = "application/apply-patch+yaml; charset=utf-8";
    req.path = path;
    req.query_string = "fieldManager=" + manager + extra;
    req.body = body;
    auto result = c.api.handle_request(req, arena);
    if (result.status_code != expected) std::cerr << path << " expected " << expected << ", got " << result.body << "\n";
    assert(result.status_code == expected);
    return result;
}

std::string config(const std::string& data) {
    auto doc = parse(base);
    doc.set("data", parse(data));
    return doc.to_string();
}

const JsonValue* fields(const JsonValue& doc, const std::string& name, const std::string& operation = "Apply") {
    const auto* list = doc.get("metadata")->get("managedFields");
    if (list) for (const auto& record : list->items()) {
        assert(record.get_string("fieldsType") == "FieldsV1");
        assert(record.get_string("apiVersion") == doc.get_string("apiVersion"));
        if (record.get_string("manager") == name && record.get_string("operation") == operation)
            return record.get("fieldsV1");
    }
    return nullptr;
}

void declarations() {
    Cluster c;
    const auto a = config(R"({"a":"x","shared":"old"})");
    const auto b = config(R"({"b":"y","shared":"old"})");
    auto dry = parse(apply(c, cm, "site", a, 201, "&dryRun=All").body);
    assert(fields(dry, "site")->get("f:data")->get("f:a") && !c.present("/registry/configmaps/default/settings"));
    auto first = parse(apply(c, cm, "site", a, 201).body);
    const auto version = first.get("metadata")->get_string("resourceVersion");
    auto again = parse(apply(c, cm, "site", config(R"({"shared":"old","a":"x"})"), 200).body);
    assert(models::json_equal(again, first));
    auto both = parse(apply(c, cm, "device", b, 200).body);
    assert(both.get("data")->members().size() == 3);
    assert(fields(both, "device")->get("f:data")->get("f:shared"));
    assert(fields(both, "site")->get("f:data")->get("f:shared"));
    const auto edit = config(R"({"b":"changed","shared":"new"})");
    auto rejected = parse(apply(c, cm, "device", edit, 409).body);
    assert(rejected.get_string("reason") == "Conflict");
    assert(rejected.get_string("message").find(".data.shared") != std::string::npos);
    const auto& cause = rejected.get("details")->get("causes")->items().front();
    assert(cause.get_string("reason") == "FieldManagerConflict" && cause.get_string("field") == ".data.shared");
    auto preview = parse(apply(c, cm, "device", edit, 200, "&force=true&dryRun=All").body);
    assert(!fields(preview, "site")->get("f:data")->get("f:shared"));
    assert(models::json_equal(c.ok(HttpMethod::Get, cm), both));
    auto forced = parse(apply(c, cm, "device", edit, 200, "&force=true").body);
    assert(fields(forced, "site")->get("f:data")->get("f:a"));
    auto stale = parse(edit);
    stale.get_mut("metadata")->set("resourceVersion", models::jstr(version));
    apply(c, cm, "device", stale.to_string(), 409, "&force=true");
    stale.get_mut("metadata")->remove("resourceVersion");
    stale.get_mut("metadata")->set("uid", models::jstr("old-object"));
    apply(c, cm, "device", stale.to_string(), 409, "&force=true");
    auto release = parse(apply(c, cm, "site", base, 200).body);
    assert(!fields(release, "site") && !release.get("data")->get("a") && release.get("data")->get_string("shared") == "new");
    auto changed = c.ok(HttpMethod::Patch, cm + "?fieldManager=edit", R"({"data":{"b":"manual"}})");
    assert(fields(changed, "edit", "Update")->get("f:data")->get("f:b"));
    assert(!fields(changed, "device")->get("f:data")->get("f:b"));
    apply(c, cm, "device", edit, 409);
    auto dropped = parse(apply(c, cm, "device", base, 200).body);
    assert(!dropped.get("data")->get("shared") && dropped.get("data")->get_string("b") == "manual");
    // A full replacement may omit the index, or send a stale copy.
    auto put = parse(config(R"({"b":"replacement"})"));
    put.get_mut("metadata")->set("managedFields", parse(R"([{"manager":"spoof"}])"));
    auto replaced = c.ok(HttpMethod::Put, cm + "?fieldManager=operator", put.to_string());
    assert(!fields(replaced, "spoof") && fields(replaced, "operator", "Update"));
    apply(c, cm, "device", edit, 409);
}

void validation() {
    Cluster c;
    apply(c, cm, "", base, 400);
    apply(c, cm, "x%0Ay", base, 400);
    apply(c, cm, "x%ed%a0%80", base, 400);
    apply(c, cm, "x%f0%9f", base, 400);
    apply(c, cm, std::string(129, 'x'), base, 400);
    apply(c, cm, "x", base, 400, "&force=sometimes");
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"name":"other"}})", 400);
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"namespace":"other"}})", 400);
    apply(c, cm, "x", R"({"apiVersion":"apps/v1","kind":"ConfigMap"})", 400);
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"Secret"})", 400);
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"uid":"old"}})", 409);
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"ConfigMap","metadata":{"managedFields":[]}})", 400);
    apply(c, cm, "x", R"({"apiVersion":"v1","kind":"ConfigMap","bogus":true})", 400, "&fieldValidation=Strict");
    apply(c, core + "configmaps", "x", base, 415);
    apply(c, pod + "/status", "x", base, 415);
    apply(c, deploy + "/scale", "x", base, 415);
    apply(c, "/api/v1/namespaces/gone/configmaps/settings", "x", base, 404);
    assert(c.count("/registry/configmaps/") == 0);

    auto large = parse(base);
    JsonValue data(models::JsonType::Object);
    for (int i = 0; i < 260; ++i) data.set(std::to_string(i), models::jstr("small"));
    large.set("data", std::move(data));
    apply(c, cm, "x", large.to_string(), 413);
    assert(c.count("/registry/configmaps/") == 0);
    auto first = apply(c, cm, "x", config(R"({"k":"a"})"), 201);
    apply(c, cm, "x", large.to_string(), 413);
    assert(models::json_equal(parse(first.body), c.ok(HttpMethod::Get, cm)));
    auto utf8 = parse(apply(c, cm, "%E8%8A%82%E7%82%B9", config(R"({"label":"a"})"), 200).body);
    assert(fields(utf8, "节点")->get("f:data")->get("f:label"));
    assert(models::compact_json_size(utf8) == utf8.to_string().size());

    // Each key fits individually, and there are fewer than 256 fields.
    // Their serialized FieldsV1 representation still exceeds 8 KiB.
    JsonValue wide(models::JsonType::Object);
    for (int i = 0; i < 80; ++i) wide.set(std::string(96, 'k') + std::to_string(i), models::jstr("v"));
    apply(c, cm, "x", config(wide.to_string()), 413);
    assert(models::json_equal(utf8, c.ok(HttpMethod::Get, cm)));
}

void scale_at_manager_limit() {
    Cluster c;
    const auto initial = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"sensors"},
        "spec":{"replicas":1,"selector":{"matchLabels":{"app":"sensors"}},
        "template":{"metadata":{"labels":{"app":"sensors"}},"spec":{"containers":[
        {"name":"app","image":"wasm://embedded/echo"}]}}}})";
    apply(c, deploy, "fleet", initial, 201);
    const auto identity = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"sensors"}})";
    auto owner = parse(identity);
    owner.get_mut("metadata")->set("labels", parse(R"({"zone":"north"})"));
    for (int i = 0; i < 11; ++i) apply(c, deploy, "site-" + std::to_string(i), owner.to_string(), 200);
    const auto full = c.ok(HttpMethod::Get, deploy);
    assert(full.get("metadata")->get("managedFields")->items().size() == 12);
    const auto scale = deploy + "/scale?fieldManager=shift";
    const auto desired = R"({"spec":{"replicas":2}})";
    assert(c.call(HttpMethod::Patch, scale, desired).status_code == 413);
    assert(models::json_equal(full, c.ok(HttpMethod::Get, deploy)));
    apply(c, deploy, "site-0", identity, 200);
    c.ok(HttpMethod::Patch, scale, desired);
    auto scaled = c.ok(HttpMethod::Get, deploy);
    assert(scaled.get("spec")->get_int("replicas") == 2);
    assert(scaled.get("metadata")->get("labels")->get_string("zone") == "north");
    assert(fields(scaled, "shift", "Update"));
}

void ownership_after_scaling() {
    Cluster c;
    const auto config = R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"sensors"},
        "spec":{"replicas":1,"selector":{"matchLabels":{"app":"sensors"}},
        "template":{"metadata":{"labels":{"app":"sensors"}},"spec":{"containers":[
        {"name":"app","image":"wasm://embedded/echo","env":[{"name":"SITE","value":"office"}]}]}}}})";
    auto one = parse(apply(c, deploy, "fleet", config, 201).body);
    const auto* tree = fields(one, "fleet")->get("f:spec");
    assert(tree->get("f:replicas"));
    assert(tree->get("f:template")->get("f:spec")->get("f:containers")->get(R"(k:{"name":"app"})")->get("f:image"));
    auto partial = parse(R"({"apiVersion":"apps/v1","kind":"Deployment","metadata":{"name":"sensors"},
        "spec":{"template":{"spec":{"containers":[{"name":"app","env":[{"name":"ROOM","value":"north"}]}]}}}})");
    auto two = parse(apply(c, deploy, "local", partial.to_string(), 200).body);
    auto container = [](const JsonValue& doc) -> const JsonValue& {
        return doc.get("spec")->get("template")->get("spec")->get("containers")->items().front();
    };
    assert(container(two).get("env")->items().size() == 2);
    partial.get_mut("spec")->get_mut("template")->get_mut("spec")->get_mut("containers")->mutable_items().front()
        .set("env", parse(R"([{"name":"SITE","value":"elsewhere"}])"));
    apply(c, deploy, "local", partial.to_string(), 409);
    c.ok(HttpMethod::Patch, deploy + "/scale?fieldManager=shift", R"({"spec":{"replicas":2}})");
    apply(c, deploy, "fleet", config, 409);
    auto omit = parse(config);
    omit.get_mut("spec")->remove("replicas");
    auto claimed = parse(apply(c, deploy, "fleet", omit.to_string(), 200).body);
    assert(claimed.get("spec")->get_int("replicas") == 2);
    assert(fields(claimed, "shift", "Update")->get("f:spec")->get("f:replicas"));
    assert(!fields(claimed, "fleet")->get("f:spec")->get("f:replicas"));
    assert(container(claimed).get("env")->items().size() == 2);
    partial.remove("spec");
    auto remaining = parse(apply(c, deploy, "local", partial.to_string(), 200).body);
    assert(container(remaining).get("env")->items().size() == 1);
    assert(!fields(remaining, "local"));
    std::string error;
    assert(!models::set_workload_scale(remaining, 3, false, "horizontal-pod-autoscaler", error));
    assert(fields(remaining, "horizontal-pod-autoscaler", "Update") && !fields(remaining, "shift", "Update"));

    // An ordinary editor can change only the value of an existing list
    // element. Its identity must survive even if the creator lets it go.
    auto manual = parse(config);
    manual.get_mut("spec")->get_mut("template")->get_mut("spec")->get_mut("containers")->mutable_items().front()
        .set("env", parse(R"([{"name":"SITE","value":"edited"}])"));
    manual.get_mut("spec")->set("replicas", models::jnum(2));
    c.ok(HttpMethod::Patch, deploy + "?fieldManager=repair", manual.to_string());
    omit.get_mut("spec")->get_mut("template")->get_mut("spec")->get_mut("containers")->mutable_items().front().remove("env");
    auto kept = parse(apply(c, deploy, "fleet", omit.to_string(), 200).body);
    auto& env = container(kept).get("env")->items().front();
    assert(env.get_string("name") == "SITE" && env.get_string("value") == "edited");
}

void pod_and_finalizers() {
    Cluster c;
    auto request = parse(R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":"probe","labels":{"app":"test"},
        "finalizers":["kube32.io/retain"]},"spec":{"containers":[{"name":"app","image":"embedded/echo",
        "ports":[{"containerPort":8080,"name":"http"}]}]},"status":{"phase":"Succeeded"}})");
    auto created = parse(apply(c, pod, "operator", request.to_string(), 201).body);
    assert(created.get("status")->get_string("phase") == "Pending");
    assert(!fields(created, "operator")->get("f:status"));
    c.ok(HttpMethod::Patch, pod + "/status", R"({"status":{"phase":"Running"}})");
    const auto defaults = R"({"apiVersion":"v1","kind":"Pod","metadata":{"name":"probe",
        "finalizers":["sampling.example.org/archive"]},"spec":{"containers":[{"name":"app",
        "ports":[{"containerPort":8080,"protocol":"TCP","name":"http"}]}]}})";
    auto second = parse(apply(c, pod, "agent", defaults, 200).body);
    assert(second.get("status")->get_string("phase") == "Running");
    assert(second.get("metadata")->get("finalizers")->items().size() == 2);
    const auto* ports = second.get("spec")->get("containers")->items().front().get("ports");
    assert(ports->items().size() == 1 && ports->items().front().get_string("name") == "http");
    auto bad = request;
    bad.get_mut("spec")->get_mut("containers")->mutable_items().front().set("env", parse(R"([{"name":"K"},{"name":"K"}])"));
    apply(c, pod, "operator", bad.to_string(), 422);
    request.get_mut("metadata")->remove("finalizers");
    auto dropped = parse(apply(c, pod, "operator", request.to_string(), 200).body);
    const auto& finalizers = dropped.get("metadata")->get("finalizers")->items();
    assert(finalizers.size() == 1 && finalizers[0].string() == "sampling.example.org/archive");
    assert(dropped.get("metadata")->get_string("uid") == created.get("metadata")->get_string("uid"));
    assert(dropped.get("status")->get_string("phase") == "Running");
}

void concurrent_writers() {
    Cluster c;
    apply(c, cm, "first", config(R"({"start":"yes"})"), 201);
    std::vector<std::thread> clients;
    for (int i = 0; i < 5; ++i) clients.emplace_back([&, i] {
        const auto key = "writer" + std::to_string(i);
        for (int n = 0; n < 12; ++n)
            apply(c, cm, key, config("{\"" + key + "\":\"" + std::to_string(n) + "\"}"), 200);
    });
    for (auto& t : clients) t.join();
    auto doc = c.ok(HttpMethod::Get, cm);
    assert(doc.get("data")->members().size() == 6 && doc.get("metadata")->get("managedFields")->items().size() == 6);
    for (int i = 0; i < 5; ++i) {
        const auto key = "writer" + std::to_string(i);
        assert(doc.get("data")->get_string(key) == "11");
        assert(fields(doc, key)->get("f:data")->get("f:" + key));
    }
}
} // namespace

int main() {
    declarations();
    validation();
    scale_at_manager_limit();
    ownership_after_scaling();
    pod_and_finalizers();
    concurrent_writers();
    std::cout << "Server-side apply ownership, concurrency, admission and scaling passed\n";
}
