#include "api/worker_access.hpp"

#include "api/access_control.hpp"
#include "api/route_handler.hpp"
#include "models/json_view.hpp"
#include "models/kube_models.hpp"
#include "models/label_selector.hpp"
#include "net/kubelet_endpoint.hpp"
#include "osal/sha256.hpp"
#include "osal/tls.hpp"

#include <algorithm>

namespace kube32::api {
namespace {

using models::JsonValue;
using osal::Sha256;
using storage::Store;
using storage::StatusCode;

// Outside /registry/: generic watch, list, namespace and backup projections
// must never serialize the verifier as an API object.
constexpr char kRoot[] = "/identity/workers/";
constexpr size_t kSecretChars = 48;  // 192 random bits. A 63-byte name still fits NVS.

std::string_view string_field(std::string_view json, std::string_view field) {
    const auto v = models::member_view(json, field);
    if (v.size() < 2 || v.front() != '"' || v.back() != '"') return {};
    return v.substr(1, v.size() - 2);
}

// The UID identifies the object across rotations, the revision identifies
// the enrollment. Reject a callback to the endpoint of a previous holder.
std::string enrollment(std::string_view meta) {
    const auto id = string_field(meta, "uid");
    const auto revision = string_field(meta, "resourceVersion");
    if (id.empty() || revision.empty()) return {};
    return std::string(id).append("/").append(revision);
}

std::string hex_digest(const Sha256::Digest& bytes) {
    if (std::none_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b != 0; })) return {};
    return Sha256::hex(bytes);
}

std::string verifier(std::string_view token) {
    return hex_digest(Sha256::of(token.data(), token.size()));
}

// The callback token is usable only on the kubelet's TLS listener. Changing
// the certificate on reboot or rotating the credential changes the token.
bool callback(std::string_view digest, std::string_view certificate, std::string& out) {
    if (!Sha256::valid_hex(digest) || certificate.empty()) return false;
    constexpr char purpose[] = "kube32.io/kubelet/callback/v1";
    Sha256 sha;
    sha.update(purpose, sizeof purpose);
    sha.update(digest.data(), digest.size());
    // The registration writes the PEM without carriage returns.
    for (size_t at = 0; at < certificate.size();) {
        const auto end = certificate.find('\r', at);
        const auto len = (end == std::string_view::npos ? certificate.size() : end) - at;
        if (len) sha.update(certificate.data() + at, len);
        at += len + 1;
    }
    auto value = hex_digest(sha.finish());
    if (value.empty()) return false;
    out = "k32p1." + value;
    return true;
}

HttpResponse failure(int code, std::string_view text) {
    const char* reason = code == 400 ? "BadRequest" : code == 403 ? "Forbidden" : code == 404 ? "NotFound" :
                         code == 405 ? "MethodNotAllowed" : code == 409 ? "Conflict" : code == 422 ? "Invalid" :
                         "ServiceUnavailable";
    return RouteHandler::make_status(code, reason, text);
}

HttpResponse unavailable() {
    return failure(503, "Worker credential storage or entropy unavailable");
}

std::string public_object(std::string_view metadata, std::string_view token = {}) {
    std::string body = R"({"apiVersion":"kube32.io/v1","kind":"WorkerCredential","metadata":)";
    body.append(metadata);
    if (!token.empty()) body.append(R"(,"status":{"token":")").append(token).append(R"("})");
    body.push_back('}');
    return body;
}

} // namespace

std::string_view worker_token_name(std::string_view token) {
    if (token.substr(0, kWorkerTokenPrefix.size()) != kWorkerTokenPrefix) return {};
    token.remove_prefix(kWorkerTokenPrefix.size());
    const auto sep = token.find('.');
    if (sep == std::string_view::npos || token.size() - sep - 1 != kSecretChars ||
        token.find_first_not_of("0123456789abcdef", sep + 1) != std::string_view::npos) return {};
    const auto name = token.substr(0, sep);
    return models::valid_namespace_name(name) ? name : std::string_view{};
}

bool WorkerIdentity::authenticate(Store& store, const HttpRequest& req) {
    if (!req.tls || req.impersonating) return false;
    const auto token = bearer_value(req);
    const auto node = worker_token_name(token);
    if (node.empty()) return false;
    std::string record;
    if (!store.get(kRoot + std::string(node), record).ok()) return false;
    const auto stored = string_field(record, "verifier");
    const auto expected = verifier(token);
    if (expected.empty() || stored.size() != expected.size()) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < expected.size(); ++i) diff |= static_cast<unsigned>(stored[i] ^ expected[i]);
    if (diff) return false;
    const auto meta = models::member_view(record, "metadata");
    if (string_field(meta, "name") != node) return false;
    binding = enrollment(meta);
    if (binding.empty()) return false;
    name = node;
    return true;
}

bool worker_serving_token(const std::string& token, std::string_view certificate, std::string& out) {
    if (token.compare(0, kWorkerTokenPrefix.size(), kWorkerTokenPrefix) != 0) {
        out = token;
        return true;
    }
    return !worker_token_name(token).empty() && callback(verifier(token), certificate, out);
}

bool kubelet_callback_token(Store& store, const std::string& name, const net::KubeletEndpoint& target,
                            const std::string& admin, std::string& out) {
    std::string record;
    auto result = store.get(kRoot + name, record);
    if (!target.worker_binding) {
        // Legacy registration. Once an enrollment exists do not forward the
        // admin credential, even while waiting for the worker to replace it.
        if (result.code != StatusCode::NotFound) return false;
        out = admin;
        return true;
    }
    if (admin.empty() || !result.ok() || !target.certificate || target.worker_binding->empty()) return false;
    const auto meta = models::member_view(record, "metadata");
    if (enrollment(meta) != *target.worker_binding || string_field(meta, "name") != name) return false;
    return callback(string_field(record, "verifier"), *target.certificate, out);
}

HttpResponse worker_credentials(Store& store, const HttpRequest& req, const RouteMatch& route, bool preview) {
    if (!req.tls) return failure(403, "Worker credentials require HTTPS");
    const bool collection = route.category == RouteCategory::WorkerCredentialsCollection;
    const bool create = collection && req.method == HttpMethod::Post;
    const bool rotate = !collection && req.method == HttpMethod::Put;
    const bool revoke = !collection && req.method == HttpMethod::Delete;
    if (!create && !rotate && !revoke && req.method != HttpMethod::Get)
        return failure(405, "Unsupported worker credential operation");
    HttpResponse response;
    response.no_store = true;
    if (collection && req.method == HttpMethod::Get) {
        response.body = R"({"apiVersion":"kube32.io/v1","kind":"WorkerCredentialList","items":[)";
        bool first = true;
        uint64_t version = 0;
        auto read = store.visit_snapshot(kRoot, [&](const std::string&, const storage::StoredValue& value) {
            if (!first) response.body += ',';
            response.body += public_object(models::member_view(*value, "metadata"));
            first = false;
            return true;
        }, version);
        if (!read.ok()) return unavailable();
        response.body += R"(],"metadata":{"resourceVersion":")" + std::to_string(version) + R"("}})";
        return response;
    }

    JsonValue input;
    std::string why;
    if ((create || rotate || (revoke && !req.body.empty())) &&
        (!models::parse_json(req.body, input, why) || !input.is_object()))
        return failure(400, "Expected a JSON object");
    const auto* requested = input.get("metadata");
    const std::string name = create && requested ? requested->get_string("name") : std::string(route.resource_name);
    if (!models::valid_namespace_name(name) || (rotate && (!requested || requested->get_string("name") != name)))
        return failure(422, "metadata.name must be the worker's DNS label");
    const std::string key = kRoot + name;
    uint64_t version = 0;
    std::string current;
    auto read = store.get_extended(key, current, &version);
    if (!read.ok() && read.code != StatusCode::NotFound) return unavailable();
    if (create && read.ok()) return failure(409, "Worker already enrolled. Rotate with the current resourceVersion");
    if (!create && !read.ok()) return failure(404, "No credential for this worker");
    const auto meta = models::member_view(current, "metadata");
    if (req.method == HttpMethod::Get) {
        response.body = public_object(meta);
        return response;
    }
    if (rotate && (requested->get_string("resourceVersion") != std::to_string(version) ||
                   (requested->get("uid") && requested->get_string("uid") != string_field(meta, "uid"))))
        return failure(409, "Specify the current worker credential resourceVersion");
    if (revoke) {
        if (const auto* pre = input.get("preconditions")) {
            if (!pre->is_object() || (pre->get("uid") && pre->get_string("uid") != string_field(meta, "uid")) ||
                (pre->get("resourceVersion") && pre->get_string("resourceVersion") != std::to_string(version)))
                return failure(409, "Worker credential precondition failed");
        }
        response.body = public_object(meta);
        if (!preview) {
            auto removed = store.remove(key, version);
            if (removed.code == StatusCode::VersionConflict) return failure(409, "Worker credential changed");
            if (!removed.ok()) return unavailable();
        }
        return response;
    }

    // Server-owned metadata only. A client may submit an object it read,
    // but cannot set its verifier, UID, owner references or finalizers.
    std::string node;
    auto lookup = store.get("/registry/nodes/" + name, node);
    if (lookup.ok()) {
        const auto labels = models::member_view(models::member_view(node, "metadata"), "labels");
        if (!models::member_view(labels, "node-role.kubernetes.io/control-plane").empty() ||
            !models::member_view(labels, "node-role.kubernetes.io/master").empty())
            return failure(422, "A control-plane Node cannot enroll as a worker");
    } else if (lookup.code != StatusCode::NotFound) return unavailable();

    JsonValue metadata(models::JsonType::Object);
    metadata.set("name", models::jstr(name));
    response.status_code = create ? 201 : 200;
    if (preview) {
        response.body = public_object(metadata.to_string());
        return response;
    }
    Sha256::Digest random{};
    if (!req.tls->random_bytes(random.data(), kSecretChars / 2)) return unavailable();
    auto secret = hex_digest(random);
    if (secret.empty()) return unavailable();
    const auto token = std::string(kWorkerTokenPrefix) + name + "." + secret.substr(0, kSecretChars);
    const auto hash = verifier(token);
    if (hash.empty() || hash == string_field(current, "verifier")) return unavailable();
    metadata.set("uid", models::jstr(rotate ? std::string(string_field(meta, "uid")) : models::generate_uid()));
    const auto now = rotate ? std::string(string_field(meta, "creationTimestamp")) : models::now_rfc3339();
    if (!now.empty()) metadata.set("creationTimestamp", models::jstr(now));
    const std::string record = R"({"verifier":")" + hash + R"(","metadata":)" + metadata.to_string() + "}";
    uint64_t written = 0;
    auto saved = store.put_extended(key, record, rotate, true, rotate ? version : 0, &written);
    if (saved.code == StatusCode::VersionConflict || saved.code == StatusCode::AlreadyExists)
        return failure(409, "Worker credential changed");
    if (!saved.ok()) return unavailable();
    metadata.set("resourceVersion", models::jstr(std::to_string(written)));
    response.body = public_object(metadata.to_string(), token);
    return response;
}

} // namespace kube32::api
