#pragma once

#include "api/http_types.hpp"

namespace kube32::osal { class Socket; }

namespace kube32::api {

enum class RouteCategory;

// Match only an advertised API group or its exact group/version path.
// The same registry drives legacy and aggregated discovery.
RouteCategory group_discovery_route(std::string_view path);
bool advertised_api_version(std::string_view version);
HttpResponse serve_discovery(const HttpRequest& req, RouteCategory category, osal::Socket* socket);

} // namespace kube32::api
