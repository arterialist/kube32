#include "api/discovery.hpp"
#include "api/chunked_stream_writer.hpp"
#include "api/route_handler.hpp"

#include <cctype>
#include <iterator>

namespace kube32::api {
namespace {

using Cat = RouteCategory;
using Writer = ChunkedStreamWriter;
using View = std::string_view;

constexpr char kAggregated[] = "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList";

// All strings below are static, JSON-safe API identifiers. Keep the
// subresources in legacy discovery order even if their parent is earlier.
enum : unsigned { Namespaced = 0, Cluster = 1, All = 2 };

struct Resource {
    const char* name;
    const char* singular;
    const char* kind;
    const char* verbs;
    unsigned flags{Namespaced};
    const char* short_name{""};
    const char* response_group{""};  // cross-group subresources use v1
};

struct Group {
    const char* name;
    const char* version;
    const Resource* resources;
    size_t size;
};

constexpr char kReadWrite[] = R"(["get","list","watch","create","update","patch","delete"])";
constexpr char kEventVerbs[] = R"(["get","list","watch","create","patch","update","delete"])";
constexpr char kReadOnly[] = R"(["get","list","watch"])";
constexpr char kList[] = R"(["get","list"])";
constexpr char kCreate[] = R"(["create"])";
constexpr char kStatus[] = R"(["get","patch","update"])";
constexpr char kGetUpdate[] = R"(["get","update"])";
constexpr char kUpdate[] = R"(["update"])";
constexpr char kGet[] = R"(["get"])";

constexpr Resource kCoreResources[] = {
    {"serviceaccounts", "serviceaccount", "ServiceAccount", kReadWrite, Namespaced, "sa"},
    {"serviceaccounts/token", "", "TokenRequest", kCreate, Namespaced, "", "authentication.k8s.io"},
    {"nodes", "node", "Node", kReadWrite, Cluster, "no"},
    {"nodes/status", "node", "Node", kStatus, Cluster},
    {"pods", "pod", "Pod", kReadWrite, Namespaced | All, "po"},
    {"pods/status", "pod", "Pod", kStatus},
    {"services", "service", "Service", kReadWrite, Namespaced | All, "svc"},
    {"pods/log", "pod", "Pod", kGet},
    {"pods/eviction", "pod", "Eviction", kCreate, Namespaced, "", "policy"},
    {"namespaces", "namespace", "Namespace", kReadWrite, Cluster, "ns"},
    {"namespaces/finalize", "", "Namespace", kUpdate, Cluster},
    {"events", "event", "Event", kEventVerbs, Namespaced, "ev"},
    {"configmaps", "configmap", "ConfigMap", kReadWrite, Namespaced, "cm"},
    {"resourcequotas", "resourcequota", "ResourceQuota", kReadWrite, Namespaced, "quota"},
    {"resourcequotas/status", "", "ResourceQuota", kGet},
    {"limitranges", "limitrange", "LimitRange", kReadWrite, Namespaced, "limits"},
    {"persistentvolumeclaims", "persistentvolumeclaim", "PersistentVolumeClaim", kReadWrite, Namespaced, "pvc"},
    {"persistentvolumeclaims/status", "", "PersistentVolumeClaim", kGet},
    {"secrets", "secret", "Secret", kReadWrite},
    {"endpoints", "endpoints", "Endpoints", kList, Namespaced, "ep"},
};

constexpr Resource kRbacResources[] = {
    {"roles", "role", "Role", kReadWrite},
    {"rolebindings", "rolebinding", "RoleBinding", kReadWrite},
};

constexpr Resource kAuthenticationResources[] = {
    {"selfsubjectreviews", "selfsubjectreview", "SelfSubjectReview", kCreate, Cluster},
};

constexpr Resource kAuthorizationResources[] = {
    {"selfsubjectaccessreviews", "selfsubjectaccessreview", "SelfSubjectAccessReview", kCreate, Cluster},
    {"selfsubjectrulesreviews", "selfsubjectrulesreview", "SelfSubjectRulesReview", kCreate, Cluster},
};

constexpr Resource kAppsResources[] = {
    {"deployments", "deployment", "Deployment", kReadWrite, Namespaced | All, "deploy"},
    {"replicasets", "replicaset", "ReplicaSet", kReadWrite, Namespaced | All, "rs"},
    {"replicasets/status", "", "ReplicaSet", kGet},
    {"replicasets/scale", "replicaset", "Scale", kStatus, Namespaced, "", "autoscaling"},
    {"controllerrevisions", "controllerrevision", "ControllerRevision", kReadOnly, Namespaced | All},
    {"daemonsets", "daemonset", "DaemonSet", kReadWrite, Namespaced | All, "ds"},
    {"daemonsets/status", "", "DaemonSet", kGet},
    {"statefulsets", "statefulset", "StatefulSet", kReadWrite, Namespaced | All, "sts"},
    {"statefulsets/status", "", "StatefulSet", kGet},
    {"statefulsets/scale", "statefulset", "Scale", kStatus, Namespaced, "", "autoscaling"},
    {"deployments/status", "deployment", "Deployment", kStatus},
    {"deployments/scale", "deployment", "Scale", kStatus, Namespaced, "", "autoscaling"},
};

constexpr Resource kBatchResources[] = {
    {"jobs", "job", "Job", kReadWrite, Namespaced | All, "job"},
    {"jobs/status", "", "Job", kGet},
    {"cronjobs", "cronjob", "CronJob", kReadWrite, Namespaced | All, "cj"},
    {"cronjobs/status", "", "CronJob", kGet},
};

constexpr Resource kAutoscalingResources[] = {
    {"horizontalpodautoscalers", "horizontalpodautoscaler", "HorizontalPodAutoscaler", kReadWrite, Namespaced | All, "hpa"},
    {"horizontalpodautoscalers/status", "", "HorizontalPodAutoscaler", kGet},
};

constexpr Resource kPolicyResources[] = {
    {"poddisruptionbudgets", "poddisruptionbudget", "PodDisruptionBudget", kReadWrite, Namespaced, "pdb"},
    {"poddisruptionbudgets/status", "", "PodDisruptionBudget", kGet},
};

constexpr Resource kEventsResources[] = {
    {"events", "event", "Event", kEventVerbs, Namespaced, "ev"},
};

constexpr Resource kCoordinationResources[] = {
    {"leases", "lease", "Lease", kReadWrite},
};

constexpr Resource kNetworkingResources[] = {
    {"ingresses", "ingress", "Ingress", kReadWrite, Namespaced, "ing"},
    {"networkpolicies", "networkpolicy", "NetworkPolicy", kReadWrite, Namespaced, "netpol"},
};

constexpr Resource kDiscoveryResources[] = {
    {"endpointslices", "endpointslice", "EndpointSlice", kList},
};

constexpr Resource kMetricsResources[] = {
    {"nodes", "", "NodeMetrics", kList, Cluster},
    {"pods", "", "PodMetrics", kList},
};

constexpr Resource kKube32Resources[] = {
    {"workercredentials", "workercredential", "WorkerCredential", R"(["get","list","create","update","delete"])", Cluster},
    {"firmwarerollouts", "firmwarerollout", "FirmwareRollout", kReadWrite, Cluster, "fwr"},
    {"devices", "device", "Device", kReadWrite, Namespaced, "dev"},
    {"devices/status", "device", "Device", kStatus},
    {"devices/activate", "device", "Status", kCreate},
    {"checkpoints", "checkpoint", "Checkpoint", kReadWrite, Namespaced, "ckpt"},
    {"checkpoints/status", "checkpoint", "Checkpoint", kStatus},
    {"checkpoints/data", "checkpoint", "Checkpoint", kGetUpdate},
};

constexpr Group kGroups[] = {
    {"", "v1", kCoreResources, std::size(kCoreResources)},
    {"rbac.authorization.k8s.io", "v1", kRbacResources, std::size(kRbacResources)},
    {"authentication.k8s.io", "v1", kAuthenticationResources, std::size(kAuthenticationResources)},
    {"authorization.k8s.io", "v1", kAuthorizationResources, std::size(kAuthorizationResources)},
    {"apps", "v1", kAppsResources, std::size(kAppsResources)},
    {"autoscaling", "v2", kAutoscalingResources, std::size(kAutoscalingResources)},
    {"batch", "v1", kBatchResources, std::size(kBatchResources)},
    {"policy", "v1", kPolicyResources, std::size(kPolicyResources)},
    {"events.k8s.io", "v1", kEventsResources, std::size(kEventsResources)},
    {"coordination.k8s.io", "v1", kCoordinationResources, std::size(kCoordinationResources)},
    {"networking.k8s.io", "v1", kNetworkingResources, std::size(kNetworkingResources)},
    {"discovery.k8s.io", "v1", kDiscoveryResources, std::size(kDiscoveryResources)},
    {"metrics.k8s.io", "v1beta1", kMetricsResources, std::size(kMetricsResources)},
    {"kube32.io", "v1", kKube32Resources, std::size(kKube32Resources)},
};

const Group* group_by_name(View path) {
    const auto slash = path.find('/');
    const View name = path.substr(0, slash);
    if (name.empty()) return nullptr;
    const View version = slash == View::npos ? View() : path.substr(slash + 1);
    if (version.find('/') != View::npos) return nullptr;
    for (const auto& group : kGroups) {
        if (name == group.name && (slash == View::npos || version == group.version)) return &group;
    }
    return nullptr;
}

const Group* named_group(View path) {
    constexpr View prefix = "/apis/";
    if (path.substr(0, prefix.size()) != prefix) return nullptr;
    return group_by_name(path.substr(prefix.size()));
}

View trim(View value) {
    const auto start = value.find_first_not_of(" \t");
    if (start == View::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

View take(View& rest, char separator) {
    const auto end = rest.find(separator);
    const auto part = trim(rest.substr(0, end));
    rest.remove_prefix(end == View::npos ? rest.size() : end + 1);
    return part;
}

bool matches(View token, View lower) {
    if (token.size() != lower.size()) return false;
    for (size_t i = 0; i < token.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(token[i])) != lower[i]) return false;
    return true;
}

// RFC 9110 quality weights expressed in thousandths. Ignore an invalid
// offer without losing the client's fallback to ordinary JSON.
int quality(View q) {
    if (q.empty() || (q.front() != '0' && q.front() != '1')) return 0;
    int weight = q.front() == '1' ? 1000 : 0;
    if (q.size() == 1) return weight;
    if (q.size() > 5 || q[1] != '.') return 0;
    int factor = 100;
    for (size_t i = 2; i < q.size(); ++i) {
        if (q[i] < '0' || q[i] > '9') return 0;
        weight += factor * (q[i] - '0');
        factor /= 10;
    }
    return weight <= 1000 ? weight : 0;
}

bool aggregated(View accept) {
    int best = 0;
    bool v2 = false;
    while (!accept.empty()) {
        View offer = take(accept, ',');
        if (!matches(take(offer, ';'), "application/json")) continue;
        View group, version, kind, profile;
        int weight = 1000;
        while (!offer.empty()) {
            View value = take(offer, ';');
            const auto key = take(value, '=');
            value = trim(value);
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                value = value.substr(1, value.size() - 2);
            if (matches(key, "g")) group = value;
            else if (matches(key, "v")) version = value;
            else if (matches(key, "as")) kind = value;
            else if (matches(key, "profile")) profile = value;
            else if (matches(key, "q")) weight = quality(value);
        }
        if (weight <= best) continue;
        if (group == "apidiscovery.k8s.io" && version == "v2" && kind == "APIGroupDiscoveryList" &&
            (profile.empty() || profile == "nopeer")) v2 = true;
        else if (group.empty() && version.empty() && kind.empty() && profile.empty()) v2 = false;
        else continue;
        best = weight;
    }
    return v2;
}

void group_version(Writer& out, const Group& g) {
    if (*g.name) {
        out.write(g.name);
        out.write_char('/');
    }
    out.write(g.version);
}

void legacy_version(Writer& out, const Group& g) {
    out.write(R"({"groupVersion":")");
    group_version(out, g);
    out.write(R"(","version":")");
    out.write(g.version);
    out.write(R"("})");
}

void legacy_group(Writer& out, const Group& g, bool standalone) {
    out.write_char('{');
    if (standalone) out.write(R"("kind":"APIGroup","apiVersion":"v1",)");
    out.write(R"("name":")");
    out.write(g.name);
    out.write(R"(","versions":[)");
    legacy_version(out, g);
    out.write(R"(],"preferredVersion":)");
    legacy_version(out, g);
    out.write_char('}');
}

void attributes(Writer& out, const Resource& r) {
    out.write(R"(,"verbs":)");
    out.write(r.verbs);
    if (*r.short_name) {
        out.write(R"(,"shortNames":[")");
        out.write(r.short_name);
        out.write(R"("])");
    }
    if (r.flags & All) out.write(R"(,"categories":["all"])");
}

void legacy_resources(Writer& out, const Group& g) {
    out.write(R"({"kind":"APIResourceList","apiVersion":"v1","groupVersion":")");
    group_version(out, g);
    out.write(R"(","resources":[)");
    for (size_t i = 0; i < g.size; ++i) {
        const auto& r = g.resources[i];
        if (i) out.write_char(',');
        out.write(R"({"name":")");
        out.write(r.name);
        out.write(R"(","singularName":")");
        out.write(r.singular);
        out.write(r.flags & Cluster ? R"(","namespaced":false)" : R"(","namespaced":true)");
        if (*r.response_group) {
            out.write(R"(,"group":")");
            out.write(r.response_group);
            out.write(R"(","version":"v1")");
        }
        out.write(R"(,"kind":")");
        out.write(r.kind);
        out.write_char('"');
        attributes(out, r);
        out.write_char('}');
    }
    out.write("]}");
}

void response_kind(Writer& out, const Group& g, const Resource& r) {
    out.write(R"(,"responseKind":{"group":")");
    out.write(*r.response_group ? r.response_group : g.name);
    out.write(R"(","version":")");
    out.write(*r.response_group ? "v1" : g.version);
    out.write(R"(","kind":")");
    out.write(r.kind);
    out.write(R"("})");
    attributes(out, r);
}

void aggregate_group(Writer& out, const Group& g) {
    out.write(R"({"metadata":{"name":")");
    out.write(g.name);
    out.write(R"("},"versions":[{"version":")");
    out.write(g.version);
    out.write(R"(","freshness":"Current","resources":[)");
    bool first = true;
    for (size_t i = 0; i < g.size; ++i) {
        const auto& r = g.resources[i];
        const View parent = r.name;
        if (parent.find('/') != View::npos) continue;
        if (!first) out.write_char(',');
        first = false;
        out.write(R"({"resource":")");
        out.write(parent);
        out.write(R"(","singularResource":")");
        out.write(r.singular);
        out.write(r.flags & Cluster ? R"(","scope":"Cluster")" : R"(","scope":"Namespaced")");
        response_kind(out, g, r);
        bool children = false;
        for (size_t j = 0; j < g.size; ++j) {
            const auto& sub = g.resources[j];
            const View name = sub.name;
            if (name.size() <= parent.size() || name[parent.size()] != '/' ||
                name.substr(0, parent.size()) != parent) continue;
            out.write(children ? "," : R"(,"subresources":[)");
            children = true;
            out.write(R"({"subresource":")");
            out.write(name.substr(parent.size() + 1));
            out.write_char('"');
            response_kind(out, g, sub);
            out.write_char('}');
        }
        if (children) out.write_char(']');
        out.write_char('}');
    }
    out.write("]}]}");
}

void serialize(Writer& out, Cat category, const Group* group, bool v2) {
    if (v2) {
        out.write(R"({"kind":"APIGroupDiscoveryList","apiVersion":"apidiscovery.k8s.io/v2","metadata":{},"items":[)");
        bool first = true;
        for (const auto& g : kGroups) {
            if ((*g.name == '\0') != (category == Cat::DiscoveryApi)) continue;
            if (!first) out.write_char(',');
            first = false;
            aggregate_group(out, g);
        }
        out.write("]}");
    } else if (category == Cat::DiscoveryApi) {
        out.write(R"({"kind":"APIVersions","versions":["v1"],)"
                  R"("serverAddressByClientCIDRs":[{"clientCIDR":"0.0.0.0/0","serverAddress":"127.0.0.1:6443"}]})");
    } else if (category == Cat::DiscoveryApis) {
        out.write(R"({"kind":"APIGroupList","apiVersion":"v1","groups":[)");
        for (size_t i = 1; i < std::size(kGroups); ++i) {
            if (i > 1) out.write_char(',');
            legacy_group(out, kGroups[i], false);
        }
        out.write("]}");
    } else if (category == Cat::DiscoveryGroup) {
        legacy_group(out, *group, true);
    } else {
        legacy_resources(out, *group);
    }
}

} // namespace

bool advertised_api_version(View version) {
    if (version.find('/') == View::npos) return version == kGroups[0].version;
    return group_by_name(version) != nullptr;
}

RouteCategory group_discovery_route(View path) {
    auto* group = named_group(path);
    if (!group) return Cat::NotFound;
    return path.find('/', 6) == View::npos ? Cat::DiscoveryGroup : Cat::DiscoveryGroupVersion;
}

HttpResponse serve_discovery(const HttpRequest& req, RouteCategory category, osal::Socket* socket) {
    HttpResponse resp;
    const bool root = category == Cat::DiscoveryApi || category == Cat::DiscoveryApis;
    const auto* group = category == Cat::DiscoveryApiV1 ? &kGroups[0] : named_group(req.path);
    if (!root && !group) return RouteHandler::make_status(404, "NotFound", "Unknown API group");
    const bool v2 = root && aggregated(req.accept);
    if (v2) resp.content_type = kAggregated;
    resp.vary_accept = root;
    if (req.method == HttpMethod::Head) return resp;

    // Never materialize the complete server inventory on a board. Finish
    // the chunk stream before returning a TLS socket to the idle pool.
    const bool keep_alive = socket && socket->is_tls() && req.keep_alive;
    Writer out = socket ? Writer(*socket, keep_alive, root) : Writer(resp.body);
    resp.is_chunked = socket != nullptr;
    out.send_headers(resp.content_type.c_str());
    serialize(out, category, group, v2);
    if (out.finish()) resp.chunk_keep_alive = keep_alive;
    else resp.status_code = 503;
    return resp;
}

} // namespace kube32::api
