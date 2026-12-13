#include "models/probe.hpp"
#include "models/availability.hpp"

namespace kube32::models {
namespace {

constexpr const char* kFields[] = {"startupProbe", "readinessProbe", "livenessProbe"};

// All traffic to a request Pod reaches its one k32_handle entry point.
// A port name must identify a TCP port on this container. A numeric port
// does not require declaring ports, as with a Kubernetes HTTP probe.
uint16_t resolve_port(const JsonValue& container, const JsonValue& http) {
    auto valid = [](const JsonValue* p) { return p && valid_replica_count(*p) && p->number() > 0 && p->number() <= 65535; };
    const auto* port = http.get("port");
    const auto* ports = container.get("ports");
    const bool named = port && port->is_string() && !port->string().empty();
    if (!named && !valid(port)) return 0;
    if (!ports || ports->items().empty()) return named ? 0 : static_cast<uint16_t>(port->number());
    for (const auto& p : ports->items()) {
        const auto* number = p.get("containerPort");
        if (!valid(number) || p.get_string("protocol", "TCP") != "TCP") continue;
        if (named ? p.get_string("name") == port->string() : number->number() == port->number())
            return static_cast<uint16_t>(number->number());
    }
    return 0;
}

std::string parse(const JsonValue& container, const JsonValue& probe, bool readiness, HttpProbe& out) {
    const auto* http = probe.get("httpGet");
    if (!http || !http->is_object() || probe.get("exec") || probe.get("tcpSocket") || probe.get("grpc"))
        return "requires an httpGet handler on this Pod";
    if (probe.get("terminationGracePeriodSeconds")) return "does not support a probe-specific termination grace period";
    if (const auto* h = http->get("host"); h && (!h->is_string() || !h->string().empty()))
        return "httpGet.host must be empty";
    if (const auto* s = http->get("scheme"); s && (!s->is_string() || (!s->string().empty() && s->string() != "HTTP")))
        return "httpGet.scheme must be HTTP";
    if (const auto* h = http->get("httpHeaders"); h && (!h->is_array() || !h->items().empty()))
        return "httpGet.httpHeaders is unsupported";
    if (http->get("protocol")) return "httpGet.protocol is unsupported";
    out.port = resolve_port(container, *http);
    if (!out.port) return "httpGet.port must identify a TCP container port in 1..65535";
    if (const auto* path = http->get("path"); path && !path->is_string()) return "httpGet.path must be a string";
    out.path = http->get_string("path");
    if (out.path.empty()) out.path = "/";
    if (out.path[0] != '/' || out.path.size() > 1024) return "httpGet.path must start with / and fit in 1024 bytes";
    for (unsigned char c : out.path) if (c <= 0x20 || c == 0x7f) return "httpGet.path must be URL encoded";
    const std::pair<const char*, uint32_t*> values[] = {
        {"initialDelaySeconds", &out.initial_delay}, {"timeoutSeconds", &out.timeout}, {"periodSeconds", &out.period},
        {"successThreshold", &out.successes}, {"failureThreshold", &out.failures}
    };
    for (const auto& [field, dest] : values) {
        const auto* v = probe.get(field);
        if (!v) continue;
        if (!valid_replica_count(*v) || (!v->number() && dest != &out.initial_delay))
            return std::string(field) + (dest == &out.initial_delay ? " must be a non-negative int32" : " must be a positive int32");
        *dest = static_cast<uint32_t>(v->number());
    }
    if (!readiness && out.successes != 1) return "successThreshold must be 1";
    return {};
}

} // namespace

std::string parse_probes(const JsonValue& spec, std::shared_ptr<const ProbePlan>& out) {
    out.reset();
    std::shared_ptr<ProbePlan> plan;
    for (const auto* group : {"containers", "initContainers", "ephemeralContainers"}) {
        const auto* containers = spec.get(group);
        if (!containers) continue;
        for (size_t i = 0; i < containers->items().size(); ++i) {
            const auto& c = containers->items()[i];
            for (size_t j = 0; j < std::size(kFields); ++j) {
                const auto* v = c.get(kFields[j]);
                if (!v) continue;
                if (i || std::string_view(group) != "containers") return "only containers[0] supports health probes";
                if (!plan) plan = std::make_shared<ProbePlan>();
                if (auto why = parse(c, *v, j == static_cast<size_t>(ProbeKind::Readiness), plan->checks[j]); !why.empty())
                    return std::string("containers[0].") + kFields[j] + " " + why;
            }
        }
    }
    out = std::move(plan);
    return {};
}

bool same_probes(const ProbePlan* a, const ProbePlan* b) {
    if (!a || !b) return a == b;
    for (size_t i = 0; i < a->checks.size(); ++i) {
        const auto& x = a->checks[i];
        const auto& y = b->checks[i];
        if (x.path != y.path || x.port != y.port || x.initial_delay != y.initial_delay || x.period != y.period ||
            x.timeout != y.timeout || x.failures != y.failures || x.successes != y.successes) return false;
    }
    return true;
}

} // namespace kube32::models
