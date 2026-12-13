#pragma once

#include "api/http_types.hpp"

#include <string>
#include <string_view>

namespace kube32::models { struct JsonValue; }
namespace kube32::net { struct KubeletEndpoint; }
namespace kube32::storage { class Store; }

namespace kube32::api {

struct RouteMatch;

// A worker proves possession of a node-specific secret on each request.
// Only a verifier and public metadata persist on the control board.
inline constexpr std::string_view kWorkerTokenPrefix = "k32w1.";
std::string_view worker_token_name(std::string_view token);
bool worker_service_caller(const models::JsonValue& pod, std::string_view node);

// The reverse connection uses a different credential, bound to the
// kubelet's serving certificate. The worker never needs the admin secret.
bool worker_serving_token(const std::string& token, std::string_view certificate, std::string& out);
bool kubelet_callback_token(storage::Store& store, const std::string& name, const net::KubeletEndpoint& target,
                            const std::string& admin, std::string& out);

HttpResponse worker_credentials(storage::Store& store, const HttpRequest& req, const RouteMatch& route, bool preview);

struct WorkerIdentity {
    std::string name, binding;

    bool authenticate(storage::Store& store, const HttpRequest& req);
    bool permits(storage::Store& store, const HttpRequest& req, const RouteMatch& route) const;
    bool assigned(const models::JsonValue& pod) const;
    bool admit_status(const models::JsonValue& input) const;
    bool can_restore(storage::Store& store, const std::string& key) const;
    HttpResponse network_peer(storage::Store& store, const HttpRequest& req, const RouteMatch& route) const;

    // Validate registration and each retry of a heartbeat against the
    // exact Node version about to be written. Only a full registration
    // publishes a new serving key.
    bool admit_node(models::JsonValue& input, const models::JsonValue* current) const;
};

} // namespace kube32::api
