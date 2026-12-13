#include "api/http_types.hpp"
#include "api/route_handler.hpp"
#include "api/table_serializer.hpp"
#include "api/chunked_stream_writer.hpp"
#include "api/http_server.hpp"
#include "api/version_info.hpp"
#include "storage/store.hpp"
#include "mem/monotonic_arena.hpp"
#include "models/kube_models.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>
#include <string>

using namespace kube32::api;
using namespace kube32::storage;
using namespace kube32::mem;
namespace models = kube32::models;

class TestBufferSink : public ISink {
public:
    std::string data;
    std::vector<std::string> chunks;

    bool write(const void* buf, size_t len) override {
        std::string s(static_cast<const char*>(buf), len);
        data += s;
        chunks.push_back(s);
        return true;
    }
};

void test_uri_normalization() {
    std::cout << "[RUN] test_uri_normalization" << std::endl;
    std::string path, query;

    normalize_uri("/version?timeout=32s", path, query);
    assert(path == "/version");
    assert(query == "timeout=32s");

    normalize_uri("/api/v1/nodes/?limit=500", path, query);
    assert(path == "/api/v1/nodes");
    assert(query == "limit=500");

    normalize_uri("/api/v1/namespaces/default/pods/", path, query);
    assert(path == "/api/v1/namespaces/default/pods");
    assert(query.empty());

    normalize_uri("/", path, query);
    assert(path == "/");
    assert(query.empty());

    std::cout << "[PASS] test_uri_normalization" << std::endl;
}

void test_route_pattern_matching() {
    std::cout << "[RUN] test_route_pattern_matching" << std::endl;

    assert(RouteHandler::match_route("/version").category == RouteCategory::DiscoveryVersion);
    assert(RouteHandler::match_route("/api").category == RouteCategory::DiscoveryApi);
    assert(RouteHandler::match_route("/apis").category == RouteCategory::DiscoveryApis);
    assert(RouteHandler::match_route("/api/v1").category == RouteCategory::DiscoveryApiV1);
    assert(RouteHandler::match_route("/apis/apps/v1").category == RouteCategory::DiscoveryGroupVersion);
    assert(RouteHandler::match_route("/openapi/v3").category == RouteCategory::DiscoveryOpenApiV3);

    assert(RouteHandler::match_route("/api/v1/nodes").category == RouteCategory::NodesCollection);
    RouteMatch nm = RouteHandler::match_route("/api/v1/nodes/esp32-node-01");
    assert(nm.category == RouteCategory::NodeItem);
    assert(nm.resource_name == "esp32-node-01");

    RouteMatch nsm = RouteHandler::match_route("/api/v1/nodes/esp32-node-01/status");
    assert(nsm.category == RouteCategory::NodeStatus);
    assert(nsm.resource_name == "esp32-node-01");
    assert(nsm.subresource == "status");

    assert(RouteHandler::match_route("/api/v1/pods").category == RouteCategory::PodsClusterCollection);
    RouteMatch pm1 = RouteHandler::match_route("/api/v1/namespaces/test-ns/pods");
    assert(pm1.category == RouteCategory::PodsNsCollection);
    assert(pm1.namespace_name == "test-ns");

    RouteMatch pm2 = RouteHandler::match_route("/api/v1/namespaces/test-ns/pods/my-pod");
    assert(pm2.category == RouteCategory::PodItem);
    assert(pm2.namespace_name == "test-ns");
    assert(pm2.resource_name == "my-pod");

    RouteMatch pm3 = RouteHandler::match_route("/api/v1/namespaces/test-ns/pods/my-pod/status");
    assert(pm3.category == RouteCategory::PodStatus);
    assert(pm3.namespace_name == "test-ns");
    assert(pm3.resource_name == "my-pod");

    RouteMatch dm1 = RouteHandler::match_route("/apis/apps/v1/namespaces/test-ns/deployments");
    assert(dm1.category == RouteCategory::DeploymentsNsCollection);

    RouteMatch dm2 = RouteHandler::match_route("/apis/apps/v1/namespaces/test-ns/deployments/my-deploy");
    assert(dm2.category == RouteCategory::DeploymentItem);

    RouteMatch dm3 = RouteHandler::match_route("/apis/apps/v1/namespaces/test-ns/deployments/my-deploy/scale");
    assert(dm3.category == RouteCategory::DeploymentScale);

    assert(RouteHandler::match_route("/unrecognized/path").category == RouteCategory::NotFound);

    std::cout << "[PASS] test_route_pattern_matching" << std::endl;
}

void test_discovery_and_method_enforcement() {
    std::cout << "[RUN] test_discovery_and_method_enforcement" << std::endl;
    StoreOptions opts;
    opts.enable_flash_persistence = false;
    auto store = create_radix_store(opts);
    RouteHandler handler(*store);
    MonotonicArena arena;

    // 1. GET /version -> 200
    HttpRequest r1;
    r1.method = HttpMethod::Get;
    r1.path = "/version";
    HttpResponse resp1 = handler.handle_request(r1, arena);
    assert(resp1.status_code == 200);
    assert(resp1.body.find("\"gitVersion\":\"v1.33.0-kube32\"") != std::string::npos);
    {
        // Build fields come from the build: an RFC 3339 UTC build time, a
        // 40-hex commit (or "" outside a checkout), the compiler and the host
        // platform. Nothing is built with Go, so goVersion is empty.
        models::JsonValue v;
        std::string err;
        assert(models::parse_json(resp1.body, v, err));
        const std::string date = v.get_string("buildDate", "");
        uint64_t ms = 0;
        assert(date.size() == 20 && date.back() == 'Z' && models::parse_rfc3339(date, ms) && ms > 0);
        const std::string commit = v.get_string("gitCommit", "?");
        assert(commit.empty() || commit.size() == 40);
        const std::string tree = v.get_string("gitTreeState", "?");
        assert(tree == "clean" || tree == "dirty" || (tree.empty() && commit.empty()));
        assert(v.get("goVersion") && v.get_string("goVersion", "?").empty());
        assert(!v.get_string("compiler", "").empty());
        const std::string platform = v.get_string("platform", "");
#if defined(__APPLE__)
        assert(platform.rfind("darwin/", 0) == 0);
#elif defined(__linux__)
        assert(platform.rfind("linux/", 0) == 0);
#endif
        assert(platform.find("xtensa") == std::string::npos);
        // The release this build is, as nodes report it
        assert(v.get_string("kube32Version", "") == kube32::api::firmware_version());
    }

    // 2. POST /version -> 405 MethodNotAllowed
    HttpRequest r2;
    r2.method = HttpMethod::Post;
    r2.path = "/version";
    HttpResponse resp2 = handler.handle_request(r2, arena);
    assert(resp2.status_code == 405);
    assert(resp2.body.find("\"reason\":\"MethodNotAllowed\"") != std::string::npos);

    // 3. DELETE /api/v1 -> 405 MethodNotAllowed
    HttpRequest r3;
    r3.method = HttpMethod::Delete;
    r3.path = "/api/v1";
    HttpResponse resp3 = handler.handle_request(r3, arena);
    assert(resp3.status_code == 405);

    // 4. PUT /api/v1/nodes -> 405 MethodNotAllowed
    HttpRequest r4;
    r4.method = HttpMethod::Put;
    r4.path = "/api/v1/nodes";
    HttpResponse resp4 = handler.handle_request(r4, arena);
    assert(resp4.status_code == 405);

    // 5. POST on node item instance -> 405
    HttpRequest r5;
    r5.method = HttpMethod::Post;
    r5.path = "/api/v1/nodes/esp32-node-01";
    HttpResponse resp5 = handler.handle_request(r5, arena);
    assert(resp5.status_code == 405);

    // 6. GET on non-existent endpoint -> 404
    HttpRequest r6;
    r6.method = HttpMethod::Get;
    r6.path = "/api/v1/namespaces/default/ghost";
    HttpResponse resp6 = handler.handle_request(r6, arena);
    assert(resp6.status_code == 404);
    assert(resp6.body.find("\"reason\":\"NotFound\"") != std::string::npos);

    // 7. GET /openapi/v3 -> index of group versions; each group document lists
    //    the fieldValidation parameter on its kinds' PATCH operations, and the
    //    server enforces fieldValidation=Strict on top-level and metadata fields
    HttpRequest r7;
    r7.method = HttpMethod::Get;
    r7.path = "/openapi/v3";
    HttpResponse resp7 = handler.handle_request(r7, arena);
    assert(resp7.status_code == 200);
    assert(resp7.body.find("\"api/v1\":{\"serverRelativeURL\":\"/openapi/v3/api/v1\"}") != std::string::npos);
    assert(resp7.body.find("\"apis/apps/v1\"") != std::string::npos);
    HttpRequest r7b;
    r7b.method = HttpMethod::Get;
    r7b.path = "/openapi/v3/api/v1";
    HttpResponse resp7b = handler.handle_request(r7b, arena);
    assert(resp7b.status_code == 200);
    assert(resp7b.body.find("\"/api/v1/namespaces/{namespace}/pods/{name}\"") != std::string::npos);
    assert(resp7b.body.find("\"kind\":\"Pod\"") != std::string::npos);
    assert(resp7b.body.find("\"name\":\"fieldValidation\"") != std::string::npos);
    HttpRequest r7c;
    r7c.method = HttpMethod::Get;
    r7c.path = "/openapi/v3/apis/nope/v1";
    assert(handler.handle_request(r7c, arena).status_code == 404);
    HttpRequest r7d;
    r7d.method = HttpMethod::Post;
    r7d.path = "/api/v1/namespaces/default/configmaps";
    r7d.query_string = "fieldValidation=Strict";
    r7d.body = "{\"apiVersion\":\"v1\",\"kind\":\"ConfigMap\",\"metadata\":{\"name\":\"x\"},\"dta\":{}}";
    HttpResponse resp7d = handler.handle_request(r7d, arena);
    assert(resp7d.status_code == 400);
    assert(resp7d.body.find("unknown field \\\"dta\\\"") != std::string::npos);
    r7d.body = "{\"apiVersion\":\"v1\",\"kind\":\"ConfigMap\",\"metadata\":{\"name\":\"x\",\"labelz\":{}},\"data\":{}}";
    assert(handler.handle_request(r7d, arena).status_code == 400);
    r7d.body = "{\"apiVersion\":\"v1\",\"kind\":\"ConfigMap\",\"metadata\":{\"name\":\"x\"},\"data\":{\"a\":\"b\"}}";
    assert(handler.handle_request(r7d, arena).status_code == 201);

    // 8. GET /apis/events.k8s.io/v1 -> 200 APIResourceList
    HttpRequest r8;
    r8.method = HttpMethod::Get;
    r8.path = "/apis/events.k8s.io/v1";
    HttpResponse resp8 = handler.handle_request(r8, arena);
    assert(resp8.status_code == 200);
    assert(resp8.body.find("\"groupVersion\":\"events.k8s.io/v1\"") != std::string::npos);
    assert(resp8.body.find("\"name\":\"events\"") != std::string::npos);
    assert(resp8.body.find("\"kind\":\"Event\"") != std::string::npos);

    // 9. Discovery takes nothing from the worker's scratch
    assert(arena.get_offset() == 0);

    // 10. HEAD /api/v1/nodes -> 200 OK with empty body
    HttpRequest r9;
    r9.method = HttpMethod::Head;
    r9.path = "/api/v1/nodes";
    HttpResponse resp9 = handler.handle_request(r9, arena);
    assert(resp9.status_code == 200);
    assert(resp9.body.empty());

    // 11. HEAD /api/v1/pods -> 200 OK with empty body
    HttpRequest r10;
    r10.method = HttpMethod::Head;
    r10.path = "/api/v1/pods";
    HttpResponse resp10 = handler.handle_request(r10, arena);
    assert(resp10.status_code == 200);
    assert(resp10.body.empty());

    // 12. HEAD /apis/apps/v1/namespaces/default/deployments -> 200 OK with empty body
    HttpRequest r11;
    r11.method = HttpMethod::Head;
    r11.path = "/apis/apps/v1/namespaces/default/deployments";
    HttpResponse resp11 = handler.handle_request(r11, arena);
    assert(resp11.status_code == 200);
    assert(resp11.body.empty());

    std::cout << "[PASS] test_discovery_and_method_enforcement" << std::endl;
}

void test_chunked_stream_writer_framing() {
    std::cout << "[RUN] test_chunked_stream_writer_framing" << std::endl;
    TestBufferSink sink;
    {
        ChunkedStreamWriter writer(sink);
        assert(writer.send_headers("application/json", 200));

        // Write 600 bytes to force at least one 512-byte chunk flush
        std::string payload(600, 'X');
        assert(writer.write(payload));
        assert(writer.finish());
    }

    // Verify headers
    assert(sink.data.find("HTTP/1.1 200 OK\r\n") != std::string::npos);
    assert(sink.data.find("Transfer-Encoding: chunked\r\n") != std::string::npos);

    // One write per frame, including the terminator in the last write.
    assert(sink.chunks.size() == 3);
    assert(sink.chunks[1] == "200\r\n" + std::string(512, 'X') + "\r\n");
    assert(sink.chunks[2] == "58\r\n" + std::string(88, 'X') + "\r\n0\r\n\r\n");

    TestBufferSink edge;
    {
        ChunkedStreamWriter writer(edge);
        assert(writer.write_char('x') && writer.flush_chunk() && writer.flush_chunk());
        assert(writer.write(std::string(512, '\0')));
        assert(writer.finish() && writer.finish());
        assert(!writer.write("late"));
    }
    assert(edge.chunks.size() == 3);
    assert(edge.chunks[0] == "1\r\nx\r\n");
    assert(edge.chunks[1] == "200\r\n" + std::string(512, '\0') + "\r\n");
    assert(edge.chunks[2] == "0\r\n\r\n");

    TestBufferSink oversized;
    {
        ChunkedStreamWriter writer(oversized);
        assert(!writer.send_headers(std::string(256, 'a').c_str()));
        assert(writer.has_error() && !writer.finish());
    }
    assert(oversized.data.empty());

    std::cout << "[PASS] test_chunked_stream_writer_framing" << std::endl;
}

// A response cut short by an exception (out of memory while it is built) does
// not end with the terminating chunk: that would present a truncated body as
// complete, and ahead of the headers it would precede the error response
void test_chunked_stream_writer_unwinding() {
    std::cout << "[RUN] test_chunked_stream_writer_unwinding" << std::endl;
    TestBufferSink sink;
    try {
        ChunkedStreamWriter writer(sink);
        writer.send_headers();
        writer.write("{\"items\":[", 10);
        throw std::bad_alloc();
    } catch (const std::bad_alloc&) {
    }
    assert(sink.data.find("HTTP/1.1 200") == 0);
    assert(sink.data.find("0\r\n\r\n") == std::string::npos);

    TestBufferSink before_headers;
    try {
        ChunkedStreamWriter writer(before_headers);
        throw std::bad_alloc();
    } catch (const std::bad_alloc&) {
    }
    assert(before_headers.data.empty());

    // Without an exception the writer ends the stream as before
    TestBufferSink done;
    {
        ChunkedStreamWriter writer(done);
        writer.send_headers();
        writer.write("{}", 2);
    }
    assert(done.data.size() >= 5 && done.data.compare(done.data.size() - 5, 5, "0\r\n\r\n") == 0);
    std::cout << "[PASS] test_chunked_stream_writer_unwinding" << std::endl;
}

void test_table_serialization_columns() {
    std::cout << "[RUN] test_table_serialization_columns" << std::endl;
    std::vector<std::string> node_jsons = {
        "{\"kind\":\"Node\",\"metadata\":{\"name\":\"esp32-node-01\"},"
        "\"status\":{\"conditions\":[{\"type\":\"Ready\",\"status\":\"True\"}],"
        "\"addresses\":[{\"type\":\"InternalIP\",\"address\":\"192.168.4.1\"}],"
        "\"nodeInfo\":{\"kubeletVersion\":\"v1.33.0-kube32\",\"osImage\":\"ESP-IDF v5.2\"}}}"
    };

    std::string table_json = TableSerializer::build_nodes_table_json(node_jsons);
    assert(table_json.find("\"kind\":\"Table\"") != std::string::npos);
    assert(table_json.find("\"name\":\"NAME\"") != std::string::npos);
    assert(table_json.find("\"name\":\"STATUS\"") != std::string::npos);
    assert(table_json.find("\"name\":\"INTERNAL-IP\"") != std::string::npos);
    assert(table_json.find("\"name\":\"OS-IMAGE\"") != std::string::npos);
    assert(table_json.find("\"esp32-node-01\"") != std::string::npos);
    assert(table_json.find("\"Ready\"") != std::string::npos);
    assert(table_json.find("\"192.168.4.1\"") != std::string::npos);

    std::cout << "[PASS] test_table_serialization_columns" << std::endl;
}

// Decode the frames a plain HTTP connection receives, excluding the headers
// and terminating chunk. TLS, single-object GETs and watches use buffered JSON.
static std::string decode_table(const TestBufferSink& sink) {
    assert(!sink.chunks.empty() && sink.chunks.front().find("as=Table") != std::string::npos);
    std::string body;
    for (size_t i = 1; i < sink.chunks.size(); ++i) {
        const auto& frame = sink.chunks[i];
        const auto offset = frame.find("\r\n") + 2;
        const size_t bytes = std::stoul(frame, nullptr, 16);
        assert(bytes <= ChunkedStreamWriter::CHUNK_CAPACITY);
        body.append(frame, offset, bytes);
    }
    assert(sink.data.substr(sink.data.size() - 5) == "0\r\n\r\n");
    return body;
}

static void test_table_transports() {
    ListMetadata page(9007199254740993ULL);
    page.continue_token = "first-page";
    page.remaining = 2;
    std::vector<std::string> deps{R"({
        "metadata":{"name":"thermostat","namespace":"west","labels":{"room":"12"}},
        "spec":{"replicas":3,"selector":{"matchLabels":{"room":"12","class":"sensor"}},
                "template":{"spec":{"containers":[{"name":"read","image":"wasm://embedded/echo"}]}}}
    })"};
    auto buffered = TableSerializer::build_deployments_table_json(deps, page);
    TestBufferSink sink;
    ChunkedStreamWriter writer(sink);
    assert(TableSerializer::serialize_deployments_table_from_json(writer, deps, page));
    assert(buffered == decode_table(sink));
    models::JsonValue doc;
    std::string error;
    assert(models::parse_json(buffered, doc, error));
    const auto& row = doc.get("rows")->items().at(0);
    const auto& cells = row.get("cells")->items();
    assert(cells.at(1).string() == "0/3" && cells.at(2).string() == "0" && cells.at(3).string() == "0");
    assert(cells.at(7).string() == "class=sensor,room=12");
    assert(row.get("object")->get("metadata")->get("labels")->get_string("room") == "12");
    assert(doc.get("metadata")->get_string("resourceVersion") == "9007199254740993");
    assert(doc.get("metadata")->get_string("continue") == page.continue_token);
    assert(doc.get("metadata")->get_int("remainingItemCount") == 2);
    const auto nodes = TableSerializer::build_nodes_table_json({
        R"({"metadata":{"name":"a"},"status":{"nodeInfo":{"osImage":"ESP \"S3\"\nrelease\\1"}}})"});
    assert(models::parse_json(nodes, doc, error));
    assert(doc.get("rows")->items().at(0).get("cells")->items().at(7).string() == "ESP \"S3\"\nrelease\\1");

    const std::vector<std::string> objects{
        "not JSON", R"({"metadata":{"name":"sample","namespace":"west"},"message":"one\u0000two"})"};
    for (const char* kind : {"Event", "Namespace", "Service", "ConfigMap", "Secret", "Lease", "Ingress", "NetworkPolicy",
                             "Endpoints", "EndpointSlice", "FirmwareRollout", "Device", "Checkpoint", "PodDisruptionBudget",
                             "Job", "DaemonSet", "PersistentVolumeClaim", "CronJob"}) {
        assert(TableSerializer::has_generic_table(kind));
        TestBufferSink stream;
        ChunkedStreamWriter output(stream);
        assert(TableSerializer::serialize_generic_table(output, kind, objects, page));
        buffered = TableSerializer::build_generic_table_json(kind, objects, page);
        assert(buffered == decode_table(stream));
        assert(models::parse_json(buffered, doc, error));
        assert(doc.get("metadata")->get_string("continue") == page.continue_token);
        assert(doc.get("rows")->items().size() == 1);
        const auto& values = doc.get("rows")->items().at(0).get("cells")->items();
        const auto& columns = doc.get("columnDefinitions")->items();
        assert(values.size() == columns.size());
        if (std::string_view(kind) == "Event") {
            assert(values.at(6).string() == std::string("one\0two", 7));
            assert(columns.at(5).get_int("priority") == 1 && columns.at(6).get_int("priority") == 0);
        }
    }
}

void test_json_recursion_depth_limit() {
    std::cout << "[RUN] test_json_recursion_depth_limit" << std::endl;

    // Shallow depth (20) should parse fine
    std::string shallow;
    for (int i = 0; i < 20; ++i) shallow += "{\"a\":";
    shallow += "1";
    for (int i = 0; i < 20; ++i) shallow += "}";

    kube32::models::JsonValue doc;
    std::string err;
    assert(kube32::models::parse_json(shallow, doc, err));

    // Deep depth (40) should be cleanly rejected with depth exceeded error
    std::string deep;
    for (int i = 0; i < 40; ++i) deep += "{\"a\":";
    deep += "1";
    for (int i = 0; i < 40; ++i) deep += "}";

    assert(!kube32::models::parse_json(deep, doc, err));
    assert(err.find("maximum JSON nesting depth exceeded") != std::string::npos);

    std::cout << "[PASS] test_json_recursion_depth_limit" << std::endl;
}

// Status lines carry the RFC 9110 reason phrase for every code the server
// and the ingress send.
void test_status_reason_phrases() {
    std::cout << "[RUN] test_status_reason_phrases" << std::endl;
    const std::pair<int, const char*> expected[] = {
        {200, "OK"}, {201, "Created"}, {400, "Bad Request"}, {404, "Not Found"}, {405, "Method Not Allowed"},
        {406, "Not Acceptable"}, {409, "Conflict"}, {410, "Gone"}, {411, "Length Required"}, {413, "Content Too Large"},
        {415, "Unsupported Media Type"}, {429, "Too Many Requests"}, {431, "Request Header Fields Too Large"},
        {500, "Internal Server Error"}, {501, "Not Implemented"}, {502, "Bad Gateway"}, {503, "Service Unavailable"},
    };
    for (const auto& e : expected) {
        assert(std::string(http_reason_phrase(e.first)) == e.second);
        assert(std::string(HttpConnection::status_text(e.first)) == e.second);
    }
    assert(std::string(http_reason_phrase(599)).empty());
    std::cout << "[PASS] test_status_reason_phrases" << std::endl;
}

// Writers that update one object at the same time (a kubelet's status
// updates, a heartbeat, kubectl patch and delete) all keep their change: an
// update that lost a race to another is applied again to the newer object.
void test_concurrent_updates_keep_every_change() {
    std::cout << "[RUN] test_concurrent_updates_keep_every_change" << std::endl;
    StoreOptions opts;
    opts.enable_flash_persistence = false;
    auto store = create_radix_store(opts);
    RouteHandler handler(*store);
    auto request = [&](HttpMethod method, const std::string& path, const std::string& body, const std::string& ct) {
        HttpRequest r;
        r.method = method;
        r.path = path;
        r.body = body;
        r.content_type = ct;
        MonotonicArena arena;
        return handler.handle_request(r, arena);
    };
    store->put("/registry/nodes/n1", "{\"kind\":\"Node\",\"metadata\":{\"name\":\"n1\"},\"status\":{}}", true);
    assert(request(HttpMethod::Post, "/api/v1/namespaces/default/pods",
                   "{\"kind\":\"Pod\",\"metadata\":{\"name\":\"p\"},\"spec\":{\"nodeName\":\"n1\",\"containers\":[{\"name\":\"c\"}]}}",
                   "application/json").status_code == 201);
    constexpr int kWriters = 4, kEach = 30;
    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w]() {
            for (int i = 0; i < kEach; ++i) {
                const std::string k = "w" + std::to_string(w) + "-" + std::to_string(i);
                const std::string patch = "{\"metadata\":{\"annotations\":{\"" + k + "\":\"v\"}}}";
                assert(request(HttpMethod::Patch, "/api/v1/nodes/n1", patch, "application/merge-patch+json").status_code == 200);
                assert(request(HttpMethod::Patch, "/api/v1/namespaces/default/pods/p", patch, "application/strategic-merge-patch+json").status_code == 200);
            }
        });
    }
    for (auto& t : writers) t.join();
    for (const char* key : {"/registry/nodes/n1", "/registry/pods/default/p"}) {
        std::string json;
        assert(store->get(key, json).ok());
        models::JsonValue doc;
        std::string err;
        assert(models::parse_json(json, doc, err));
        const models::JsonValue* ann = doc.get("metadata")->get("annotations");
        assert(ann && ann->members().size() == static_cast<size_t>(kWriters * kEach));
    }
    // kubectl delete while the kubelet reports status: the pod stays terminating
    std::atomic<bool> stop{false};
    std::thread kubelet([&]() {
        for (int i = 0; !stop.load(); ++i) {
            request(HttpMethod::Patch, "/api/v1/namespaces/default/pods/p/status",
                    "{\"status\":{\"phase\":\"Running\",\"podIP\":\"10.0.0." + std::to_string(i % 200) + "\"}}", "application/merge-patch+json");
        }
    });
    assert(request(HttpMethod::Delete, "/api/v1/namespaces/default/pods/p", "", "").status_code == 200);
    for (int i = 0; i < 50; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop.store(true);
    kubelet.join();
    std::string json;
    assert(store->get("/registry/pods/default/p", json).ok());
    assert(json.find("\"deletionTimestamp\"") != std::string::npos);
    std::cout << "[PASS] test_concurrent_updates_keep_every_change" << std::endl;
}

int main() {
    std::cout << "=== Running Kube32 API Server & Router Unit Tests ===" << std::endl;
    test_status_reason_phrases();
    test_uri_normalization();
    test_route_pattern_matching();
    test_discovery_and_method_enforcement();
    test_chunked_stream_writer_framing();
    test_chunked_stream_writer_unwinding();
    test_table_serialization_columns();
    test_table_transports();
    test_json_recursion_depth_limit();
    test_concurrent_updates_keep_every_change();
    std::cout << "=== All API Server Tests Passed Successfully ===" << std::endl;
    return 0;
}
