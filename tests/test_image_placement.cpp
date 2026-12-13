#include "api_test_cluster.hpp"
#include "controller/limit_range.hpp"
#include "embedded/embedded_blobs.hpp"
#include "kubelet/node_status_reporter.hpp"
#include "models/image.hpp"
#include "osal/sha256.hpp"
#include "runtime/wasm_runtime.hpp"
#include "scheduler/scheduler.hpp"
#include "storage/persist_policy.hpp"

using namespace kube32;
using namespace kube32::test;

namespace {

const std::string pods = "/api/v1/namespaces/default/pods";
const std::string digest(64, 'a');
const std::string other(64, 'b');

std::string manifest(const std::string& ref, const std::string& name = "read") {
    return R"({"metadata":{"name":")" + name + R"("},"spec":{"containers":[{"name":"read","image":")" +
           ref + R"(","resources":{"requests":{"memory":"8Ki"}}}]}})";
}

std::string node(const std::string& name, const std::string& ref = "", const std::string& capacity = "2Mi") {
    std::string images;
    if (ref != "legacy") {
        images = R"("images":[)";
        if (!ref.empty()) images += R"({"names":[")" + ref + R"("],"sizeBytes":8192})";
        images += "],";
    }
    return R"({"metadata":{"name":")" + name + R"("},"status":{)" + images +
        R"("conditions":[{"type":"Ready","status":"True"}],"allocatable":{"memory":")" + capacity + R"(","pods":"16"}}})";
}

void registry() {
    auto& registry = runtime::ImageRegistry::instance();
    kubelet::NodeStatusReporter reporter("board", "127.0.0.1");
    auto t = reporter.collect_telemetry();
    auto empty = parse(reporter.build_registration_json(t));
    assert(empty.get("status")->get("images")->items().empty());
    size_t n = 0;
    const auto* images = embedded::images(n);
    registry.add_all(images, n);
    const auto raw = reporter.build_registration_json(t);
    std::vector<char> buffer(reporter.registration_buffer_bytes());
    mem::FixedText fixed(buffer.data(), buffer.size());
    assert(reporter.write_registration_json(fixed, t) && fixed.view() == raw);
    auto registered = parse(raw);
    auto over_old = parse(reporter.build_registration_json(t, true));
    assert(reporter.write_registration_json(fixed, t, true));
    assert(registered.get("status")->get("images")->items().size() == n);
    assert(models::json_equal(*registered.get("status")->get("images"), *over_old.get("status")->get("images")));
    const auto heartbeat = reporter.build_heartbeat_patch_json(t, false);
    assert(!parse(heartbeat).get("status")->get("images"));
    for (size_t i = 0; i < n; ++i) {
        const auto& entry = images[i];
        const auto hash = osal::Sha256::hex(osal::Sha256::of(entry.data, entry.len));
        assert(entry.sha256 && hash == entry.sha256);
        const auto ref = std::string("embedded/") + entry.name + ":v2@sha256:" + hash;
        const auto* img = registry.resolve("wasm://" + ref);
        assert(img && img->data == entry.data && registry.resolve(ref) == img);
        assert(!registry.resolve(std::string("wasm://inline/") + entry.name));
        assert(!registry.resolve(std::string("embedded/") + entry.name + "@sha256:" + other));
        size_t bytes = 0;
        assert(models::match_image(models::EmbeddedReference(ref), registered, &bytes) == models::ImageMatch::Available);
        assert(bytes == entry.len);
    }
    std::cout << n << " embedded images, registration " << raw.size() << " B, heartbeat " << heartbeat.size() << " B\n";
}

void matching() {
    const auto target = parse(node("c3", "embedded/meter@sha256:" + digest));
    const auto bare = parse(node("c3"));
    const auto legacy = parse(node("old", "legacy"));
    const auto name = models::EmbeddedReference("wasm://embedded/meter:latest");
    assert(models::match_image(name, legacy) == models::ImageMatch::Unknown);
    assert(models::match_image(name, target) == models::ImageMatch::Available);
    assert(models::match_image(name, bare) == models::ImageMatch::Missing);
    auto wanted = parse(manifest("embedded/meter:v1@sha256:" + digest));
    const auto ref = models::required_image(wanted);
    assert(ref.pinned() && models::match_image(ref, legacy) == models::ImageMatch::Missing);
    assert(models::match_image(ref, target) == models::ImageMatch::Available);
    assert(models::match_image(ref, parse(node("c3", "embedded/meter@sha256:" + other))) == models::ImageMatch::Missing);
    assert(models::hash_images(123, legacy.get("status")) != models::hash_images(123, bare.get("status")));
    const auto key = "/registry/nodes/c3";
    assert(storage::durable_fingerprint(key, target.to_string()) != storage::durable_fingerprint(key, bare.to_string()));
    Cluster c;
    for (const auto* bad : {"embedded/", "embedded/meter:", "embedded/meter@sha512:a", "wasm://embedded/meter@",
                            "wasm://embedded/meter@sha256:1", "embedded/../meter"}) {
        assert(c.call(HttpMethod::Post, pods, manifest(bad)).status_code == 422);
    }
    for (const auto* other_ref : {"wasm://sd/meter", "blob/meter", "registry.test/meter:v2", "inline/meter", "meter"})
        assert(!models::required_image(parse(manifest(other_ref))).required());
    auto fallback = parse(manifest("embedded/meter"));
    fallback.get_mut("metadata")->set("annotations", parse(R"({"kube32.io/wasm-base64":"AA=="})"));
    assert(!models::required_image(fallback).required());
}

void placement() {
    Cluster c;
    auto scheduler = scheduler::create_scheduler(*c.store);
    auto set = [&](const std::string& board, const std::string& image, const std::string& memory = "2Mi") {
        assert(c.store->put("/registry/nodes/" + board, node(board, image, memory), true).ok());
    };
    set("a", "legacy");
    set("b", "");
    const auto pinned = "embedded/meter@sha256:" + digest;
    auto created = c.ok(HttpMethod::Post, pods, manifest(pinned));
    const auto uid = created.get("metadata")->get_string("uid");
    assert(!scheduler->schedule_pod("read", "default").scheduled);
    set("b", "embedded/meter@sha256:" + other);
    assert(scheduler->pick_node(manifest("embedded/meter:v1"), "").target_node == "b");
    assert(!scheduler->schedule_pod("read", "default").scheduled);
    set("c", pinned, "9Ki");
    // The module is absent from the control board. A worker reports its
    // length. Compiled code and stack must fit alongside linear memory.
    auto result = scheduler->schedule_pod("read", "default");
    assert(!result.scheduled && result.failure_reason.find("Insufficient memory") != std::string::npos);
    set("c", pinned);
    assert(scheduler->schedule_pod("read", "default").target_node == "c");
    auto bound = c.ok(HttpMethod::Get, pods + "/read");
    assert(bound.get("metadata")->get_string("uid") == uid);
    const auto bytes = scheduler::extract_pod_resource_requests(bound.to_string()).memory_bytes;
    assert(bytes > 8192 && bound.get("spec")->get("overhead"));
    auto patched = c.ok(HttpMethod::Patch, pods + "/read", R"({"metadata":{"labels":{"site":"lab"}}})");
    assert(scheduler::extract_pod_resource_requests(patched.to_string()).memory_bytes == bytes);

    // A copy of the control plane's module under a different name must
    // not hide a larger worker build of the requested module.
    static const uint8_t module[]{0, 97, 115, 109, 1, 0, 0, 0};
    runtime::ImageRegistry::instance().add({"meter", module, sizeof(module), digest.c_str()});
    auto worker = parse(node("b", "embedded/meter@sha256:" + other));
    auto& inventory = worker.get_mut("status")->get_mut("images")->mutable_items();
    inventory[0].set("sizeBytes", parse("131072"));
    inventory.push_back(parse(R"({"names":["embedded/backup@sha256:)" + digest + R"("],"sizeBytes":8})"));
    assert(c.store->put("/registry/nodes/b", worker.to_string(), true).ok());
    auto alias = parse(manifest("embedded/meter"));
    auto original = alias;
    const auto local_bytes = runtime::set_pod_overhead(original);
    controller::set_admitted_overhead(*c.store, alias);
    assert(models::parse_quantity(alias.get("spec")->get("overhead")->get_string("memory")) > local_bytes);
}

} // namespace

int main() {
    registry();
    matching();
    placement();
}
