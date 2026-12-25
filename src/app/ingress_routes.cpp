#include "app/ingress_routes.hpp"
#include "ipc/channel.hpp"
#include "models/service.hpp"
#include "storage/store.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>

namespace kube32::app {

namespace {

std::string_view normalize_host_into(std::string_view host_header, char* stack_buf, size_t stack_cap, std::string& overflow) {
    std::string_view h = host_header;
    while (!h.empty() && h.front() == ' ') h.remove_prefix(1);
    while (!h.empty() && h.back() == ' ') h.remove_suffix(1);
    if (!h.empty() && h.front() == '[') {
        size_t close = h.find(']');
        h = (close == std::string_view::npos) ? h : h.substr(0, close + 1);
    } else {
        size_t colon = h.rfind(':');
        if (colon != std::string_view::npos) h = h.substr(0, colon);
    }
    if (!h.empty() && h.back() == '.') h.remove_suffix(1);
    if (h.size() <= stack_cap) {
        for (size_t i = 0; i < h.size(); ++i) {
            stack_buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(h[i])));
        }
        return std::string_view(stack_buf, h.size());
    }
    overflow.resize(h.size());
    for (size_t i = 0; i < h.size(); ++i) {
        overflow[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(h[i])));
    }
    return overflow;
}

} // namespace

std::string normalize_host(std::string_view host_header) {
    char stack_buf[256];
    std::string overflow;
    std::string_view v = normalize_host_into(host_header, stack_buf, sizeof(stack_buf), overflow);
    return overflow.empty() ? std::string(v) : std::move(overflow);
}

bool path_matches(PathMatch match, std::string_view rule_path, std::string_view path) {
    if (match == PathMatch::Exact) return path == rule_path;
    if (rule_path == "/") return !path.empty() && path.front() == '/';
    if (path.size() < rule_path.size() || path.compare(0, rule_path.size(), rule_path) != 0) return false;
    return path.size() == rule_path.size() || path[rule_path.size()] == '/';
}

static bool host_matches_wildcard(std::string_view pattern, std::string_view host) {
    // "*.example.com" matches "a.example.com", not "example.com" or "a.b.example.com"
    std::string_view suffix = pattern.substr(1);   // ".example.com"
    if (host.size() <= suffix.size()) return false;
    if (host.compare(host.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    std::string_view label = host.substr(0, host.size() - suffix.size());
    return !label.empty() && label.find('.') == std::string_view::npos;
}

const IngressRoute* RouteTable::match(std::string_view host_header, std::string_view path) const {
    char host_buf[256];
    std::string host_overflow;
    const std::string_view host = normalize_host_into(host_header, host_buf, sizeof(host_buf), host_overflow);
    // Single pass: exact host (0) beats wildcard host (1) which beats any host (2).
    // Note: Kubernetes Ingress semantics restrict path matching to routes in the
    // best host specificity group that exists in `routes` (even if no path matches
    // in that group), so track `best_group` independently of path match.
    int best_group = 3;
    const IngressRoute* best = nullptr;
    for (const auto& r : routes) {
        int g = -1;
        if (r.host.empty()) {
            g = 2;
        } else if (r.host[0] == '*') {
            if (best_group >= 1 && host_matches_wildcard(r.host, host)) g = 1;
        } else if (r.host == host) {
            g = 0;
        }
        if (g < 0 || g > best_group) continue;
        if (g < best_group) {
            best_group = g;
            best = nullptr;
        }
        if (!path_matches(r.match, r.path, path)) continue;
        if (!best || r.path.size() > best->path.size() ||
            (r.path.size() == best->path.size() && r.match == PathMatch::Exact && best->match == PathMatch::Prefix)) {
            best = &r;
        }
    }
    if (best) return best;
    return has_default ? &default_backend : nullptr;
}

std::string bundle_relative_path(const IngressRoute& route, std::string_view request_path) {
    std::string_view rest = request_path;
    if (route.match == PathMatch::Prefix && route.path != "/" && rest.size() >= route.path.size()) {
        rest = rest.substr(route.path.size());
    }
    if (rest.empty() || rest.front() != '/') return "/" + std::string(rest);
    return std::string(rest);
}

// ---------------------------------------------------------------------------
// Table construction
// ---------------------------------------------------------------------------
namespace {

using models::ServiceInfo;

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
    return std::string(s);
}

std::string annotation(const models::JsonValue* meta, const char* key) {
    if (!meta) return {};
    const models::JsonValue* ann = meta->get("annotations");
    if (!ann || !ann->is_object()) return {};
    const models::JsonValue* v = ann->get(key);
    return (v && v->is_string()) ? v->string() : std::string();
}

struct BackendRef {
    bool is_service{false};
    std::string service_name;
    int64_t port_number{0};
    std::string port_name;
    bool is_bundle{false};
    std::string bundle;
    std::string unsupported;   // non-empty: a resource kind this controller does not serve
};

bool parse_backend(const models::JsonValue* b, BackendRef& out) {
    if (!b || !b->is_object()) return false;
    if (const models::JsonValue* svc = b->get("service"); svc && svc->is_object()) {
        out.is_service = true;
        out.service_name = svc->get_string("name", "");
        if (const models::JsonValue* port = svc->get("port"); port && port->is_object()) {
            out.port_number = port->get_int("number", 0);
            out.port_name = port->get_string("name", "");
        }
        return !out.service_name.empty();
    }
    if (const models::JsonValue* res = b->get("resource"); res && res->is_object()) {
        std::string group = res->get_string("apiGroup", "");
        std::string kind = res->get_string("kind", "");
        if (group == kStaticBundleGroup && kind == kStaticBundleKind) {
            out.is_bundle = true;
            out.bundle = res->get_string("name", "");
            return !out.bundle.empty();
        }
        out.unsupported = group + "/" + kind;
        return false;
    }
    return false;
}

void resolve_service(IngressRoute& route, const std::string& ns, const BackendRef& ref, const models::ServiceIndex& index) {
    route.kind = BackendKind::Service;
    route.service = ns + "/" + ref.service_name;
    const ServiceInfo* svc = nullptr;
    for (const auto& s : index.services) {
        if (s.ns == ns && s.name == ref.service_name) { svc = &s; break; }
    }
    if (!svc) { route.unavailable = "service " + route.service + " not found"; return; }
    models::select_on_demand(index.drivers, ns, svc->selector, route.devices);
    const models::ServicePort* port = nullptr;
    for (const auto& p : svc->ports) {
        if ((ref.port_number && p.port == ref.port_number) || (!ref.port_name.empty() && p.name == ref.port_name)) { port = &p; break; }
    }
    if (!port && !ref.port_number && ref.port_name.empty() && svc->ports.size() == 1) port = &svc->ports[0];
    if (!port) { route.unavailable = "service " + route.service + " has no matching port"; return; }
    if (svc->selector.empty()) { route.unavailable = "service " + route.service + " has no selector"; return; }
    for (const auto* pod : svc->pods) {
        const auto target = port->target(*pod);
        if (!target || !pod->ready || pod->terminating) continue;
        IngressEndpoint ep;
        ep.pod = pod->ns + "/" + pod->name;
        if (svc->publishes_hostname(*pod)) ep.hostname = pod->hostname;
        ep.ip = pod->ip;
        ep.target_port = target;
        ep.port = pod->node_port ? pod->node_port : target;
        route.endpoints.push_back(std::move(ep));
    }
    if (route.endpoints.empty()) route.unavailable = "no ready pod selected by service " + route.service;
}

// "path=topic,topic;path2=topic" (';' or newlines between streams)
std::vector<std::pair<std::string, std::vector<std::string>>> parse_event_streams(const std::string& value) {
    std::vector<std::pair<std::string, std::vector<std::string>>> out;
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find_first_of(";\n", start);
        if (end == std::string::npos) end = value.size();
        std::string item = trim(std::string_view(value).substr(start, end - start));
        start = end + 1;
        size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string path = trim(std::string_view(item).substr(0, eq));
        if (path.empty() || path[0] != '/') continue;
        std::vector<std::string> topics;
        std::string_view rest = std::string_view(item).substr(eq + 1);
        size_t ts = 0;
        while (ts <= rest.size()) {
            size_t te = rest.find(',', ts);
            if (te == std::string_view::npos) te = rest.size();
            std::string t = trim(rest.substr(ts, te - ts));
            if (!t.empty()) topics.push_back(t);
            ts = te + 1;
        }
        if (!topics.empty()) out.emplace_back(std::move(path), std::move(topics));
    }
    return out;
}

std::string clean_prefix(std::string path) {
    if (path.empty() || path[0] != '/') path.insert(path.begin(), '/');
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

} // namespace

bool resolve_service_endpoints(const std::string& ns, const std::string& name, uint16_t port,
                               const std::vector<std::string>& service_jsons, const std::vector<std::string>& pod_jsons,
                               std::vector<IngressEndpoint>& out, std::string& why, const std::vector<std::string>& node_jsons) {
    models::ServiceIndex index;
    for (const auto& j : service_jsons) index.add_service(j);
    for (const auto& j : node_jsons) index.add_node(j);
    for (const auto& j : pod_jsons) index.add_pod(j);
    index.sort_pods();
    std::vector<models::OnDemandDevice> devices;
    return resolve_service_endpoints(ns, name, port, index, out, why, devices);
}

bool resolve_service_endpoints(const std::string& ns, const std::string& name, uint16_t port,
                               const models::ServiceIndex& index, std::vector<IngressEndpoint>& out, std::string& why,
                               std::vector<models::OnDemandDevice>& devices) {
    BackendRef ref;
    ref.is_service = true;
    ref.service_name = name;
    ref.port_number = port;
    if (!port) {
        for (const auto& s : index.services) {
            if (s.ns == ns && s.name == name && !s.ports.empty()) { ref.port_number = s.ports.front().port; break; }
        }
    }
    IngressRoute route;
    resolve_service(route, ns, ref, index);
    out = std::move(route.endpoints);
    why = std::move(route.unavailable);
    devices = std::move(route.devices);
    return !out.empty();
}

namespace {

struct Ingress {
    std::string key;
    models::JsonValue doc;
};

void add_ingress(std::vector<Ingress>& ingresses, const std::string& json) {
    Ingress ing;
    std::string err;
    if (!models::parse_json(json, ing.doc, err)) return;
    const auto* meta = ing.doc.get("metadata");
    if (!meta) return;
    const auto* spec = ing.doc.get("spec");
    const auto cls = spec ? spec->get_string("ingressClassName") : "";
    if (!cls.empty() && cls != kIngressClassName) return;
    ing.key = meta->get_string("namespace", "default") + "/" + meta->get_string("name");
    ingresses.push_back(std::move(ing));
}

void collect_services(const Ingress& ing, std::set<std::string>& keys) {
    const auto* spec = ing.doc.get("spec");
    if (!spec) return;
    auto add = [&](const models::JsonValue* backend) {
        BackendRef ref;
        if (parse_backend(backend, ref) && ref.is_service)
            keys.insert("/registry/services/" + ing.key.substr(0, ing.key.find('/') + 1) + ref.service_name);
    };
    add(spec->get("defaultBackend"));
    const auto* rules = spec->get("rules");
    if (!rules) return;
    for (const auto& rule : rules->items()) {
        const auto* http = rule.get("http");
        const auto* paths = http ? http->get("paths") : nullptr;
        if (paths) for (const auto& path : paths->items()) add(path.get("backend"));
    }
}

std::shared_ptr<RouteTable> assemble(const std::vector<Ingress>& ingresses, const models::ServiceIndex& backends,
                                     const RouteTable* previous) {
    auto table = std::make_shared<RouteTable>();
    for (const auto& ing : ingresses) {
        const auto* meta = ing.doc.get("metadata");
        const auto* spec = ing.doc.get("spec");
        const std::string ns = meta->get_string("namespace", "default");

        IngressInfo info;
        info.key = ing.key;
        info.stats_topic = trim(annotation(meta, "kube32.io/stats-topic"));
        if (const models::JsonValue* st = ing.doc.get("status")) {
            if (const models::JsonValue* lb = st->get("loadBalancer")) {
                const models::JsonValue* list = lb->get("ingress");
                if (list && list->is_array() && !list->items().empty()) info.address_ip = list->items()[0].get_string("ip", "");
            }
        }
        if (previous) {
            for (const auto& old : previous->ingresses) {
                if (old.key == info.key) { info.counters = old.counters; break; }
            }
        }
        if (!info.counters) info.counters = std::make_shared<IngressCounters>();
        const uint16_t index = static_cast<uint16_t>(table->ingresses.size());
        table->ingresses.push_back(std::move(info));

        std::vector<std::string> hosts;
        bool any_host = false;
        auto backend_route = [&](const std::string& host, const std::string& path, PathMatch match, const BackendRef& ref) {
            IngressRoute r;
            r.host = host;
            r.path = path;
            r.match = match;
            r.ingress = index;
            if (ref.is_bundle) {
                r.kind = BackendKind::StaticBundle;
                r.bundle = ref.bundle;
            } else {
                resolve_service(r, ns, ref, backends);
            }
            return r;
        };

        const models::JsonValue* rules = spec ? spec->get("rules") : nullptr;
        if (rules && rules->is_array()) {
            for (const auto& rule : rules->items()) {
                std::string host = normalize_host(rule.get_string("host", ""));
                if (host.empty()) any_host = true;
                else if (std::find(hosts.begin(), hosts.end(), host) == hosts.end()) hosts.push_back(host);
                const models::JsonValue* http = rule.get("http");
                const models::JsonValue* paths = http ? http->get("paths") : nullptr;
                if (!paths || !paths->is_array()) continue;
                for (const auto& p : paths->items()) {
                    BackendRef ref;
                    if (!parse_backend(p.get("backend"), ref)) continue;
                    std::string type = p.get_string("pathType", "Prefix");
                    PathMatch match = (type == "Exact") ? PathMatch::Exact : PathMatch::Prefix;
                    std::string path = p.get_string("path", "/");
                    if (match == PathMatch::Prefix) path = clean_prefix(path);
                    else if (path.empty() || path[0] != '/') continue;
                    table->routes.push_back(backend_route(host, path, match, ref));
                }
            }
        }
        if (hosts.empty()) any_host = true;

        if (spec && !table->has_default) {
            BackendRef ref;
            if (parse_backend(spec->get("defaultBackend"), ref)) {
                table->default_backend = backend_route("", "/", PathMatch::Prefix, ref);
                table->has_default = true;
            }
        }

        std::vector<std::string> route_hosts = hosts;
        if (any_host) route_hosts.push_back(std::string());
        auto add_annotation_route = [&](const std::string& path, BackendKind kind, const std::vector<std::string>& topics) {
            uint32_t stream_id = 0;
            if (kind == BackendKind::EventStream) {
                std::string ident = ing.key + "|" + path;
                for (const auto& t : topics) ident += "|" + t;
                stream_id = ipc::fnv1a_32(ident);
                if (stream_id == 0) stream_id = 1;
            }
            // The Devices whose readings the stream carries
            std::vector<models::OnDemandDevice> devices;
            const size_t prefix = std::strlen(models::kDeviceTopicPrefix);
            for (const auto& t : topics) {
                if (t.size() <= prefix || t.compare(0, prefix, models::kDeviceTopicPrefix) != 0) continue;
                for (const auto& d : backends.drivers) {
                    if (d.ns == ns && d.device.name == t.substr(prefix)) devices.push_back(d.device);
                }
            }
            for (const auto& h : route_hosts) {
                IngressRoute r;
                r.host = h;
                r.path = path;
                r.match = PathMatch::Exact;
                r.kind = kind;
                r.ingress = index;
                r.topics = topics;
                r.stream_id = stream_id;
                r.devices = devices;
                table->routes.push_back(std::move(r));
            }
        };
        for (auto& stream : parse_event_streams(annotation(meta, "kube32.io/event-stream"))) {
            for (const auto& t : stream.second) {
                if (t.rfind("kube32.", 0) == 0) continue;
                if (std::find(table->channel_topics.begin(), table->channel_topics.end(), t) == table->channel_topics.end()) {
                    table->channel_topics.push_back(t);
                }
            }
            add_annotation_route(stream.first, BackendKind::EventStream, stream.second);
        }
        std::string telemetry = trim(annotation(meta, "kube32.io/cluster-telemetry"));
        if (!telemetry.empty() && telemetry[0] == '/') add_annotation_route(telemetry, BackendKind::Telemetry, {});
    }

    // Identical host+path+type in two Ingresses: the first (namespace/name order) wins
    std::vector<IngressRoute> unique;
    unique.reserve(table->routes.size());
    for (auto& r : table->routes) {
        bool dup = false;
        for (const auto& u : unique) {
            if (u.host == r.host && u.path == r.path && u.match == r.match) { dup = true; break; }
        }
        if (!dup) unique.push_back(std::move(r));
    }
    table->routes = std::move(unique);
    return table;
}

} // namespace

std::shared_ptr<RouteTable> build_route_table(storage::Store& store, const RouteTable* previous) {
    std::vector<Ingress> ingresses;
    if (!store.visit("/registry/ingresses/", [&](const std::string&, const std::string& json) {
            add_ingress(ingresses, json);
            return true;
        }).ok()) return {};
    models::ServiceIndex index;
    if (!ingresses.empty()) {
        std::set<std::string> keys;
        for (const auto& ing : ingresses) collect_services(ing, keys);
        if (!index.load_for_ingress(store, keys)) return {};
    }
    return assemble(ingresses, index, previous);
}

std::shared_ptr<RouteTable> build_route_table(const std::vector<std::string>& ingress_jsons,
                                              const std::vector<std::string>& service_jsons,
                                              const std::vector<std::string>& pod_jsons,
                                              const RouteTable* previous,
                                              const std::vector<std::string>& node_jsons,
                                              const std::vector<std::string>& device_jsons) {
    std::vector<Ingress> ingresses;
    for (const auto& j : ingress_jsons) add_ingress(ingresses, j);
    // Mirror the store's namespace/name order when given unsorted snapshots.
    std::sort(ingresses.begin(), ingresses.end(), [](const Ingress& a, const Ingress& b) { return a.key < b.key; });
    models::ServiceIndex index;
    for (const auto& j : service_jsons) index.add_service(j);
    for (const auto& j : node_jsons) index.add_node(j);
    for (const auto& j : device_jsons) index.add_device(j);
    for (const auto& j : pod_jsons) index.add_pod(j);
    index.sort_pods();
    return assemble(ingresses, index, previous);
}

} // namespace kube32::app
