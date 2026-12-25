#include "api/table_serializer.hpp"
#include "models/device.hpp"
#include "models/volume.hpp"
#include "osal/thread.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <initializer_list>

namespace kube32::api {

namespace {
// Keep column definitions as data in flash. Both the buffered (TLS, pages,
// watches) and socket paths use this table and the same row printers.
struct Column {
    const char* name;
    bool wide;
    constexpr Column(const char* n = nullptr, bool w = false) : name(n), wide(w) {}
};

struct Table {
    std::string_view kind;
    Column columns[11];
};

constexpr Table kNodes{"Node", {"NAME", "STATUS", "ROLES", "AGE", "VERSION", {"INTERNAL-IP", true}, {"EXTERNAL-IP", true},
                                 {"OS-IMAGE", true}, {"KERNEL-VERSION", true}, {"CONTAINER-RUNTIME", true}}};
constexpr Table kPods{"Pod", {"NAME", "READY", "STATUS", "RESTARTS", "AGE", {"IP", true}, {"NODE", true},
                               {"NOMINATED NODE", true}, {"READINESS GATES", true}}};
constexpr Table kDeployments{"Deployment", {"NAME", "READY", "UP-TO-DATE", "AVAILABLE", "AGE", {"CONTAINERS", true},
                                             {"IMAGES", true}, {"SELECTOR", true}}};

constexpr Table kGeneric[] = {
    {"Event", {"LAST SEEN", "TYPE", "REASON", "OBJECT", {"SUBOBJECT", true}, {"SOURCE", true}, "MESSAGE", {"FIRST SEEN", true}, {"COUNT", true}, {"NAME", true}}},
    {"Namespace", {"NAME", "STATUS", "AGE"}},
    {"ResourceQuota", {"NAME", "REQUEST", "LIMIT", "AGE"}},
    {"LimitRange", {"NAME", "CREATED AT"}},
    {"Service", {"NAME", "TYPE", "CLUSTER-IP", "EXTERNAL-IP", "PORT(S)", "AGE", {"SELECTOR", true}}},
    {"ConfigMap", {"NAME", "DATA", "AGE"}},
    {"Secret", {"NAME", "TYPE", "DATA", "AGE"}},
    {"ServiceAccount", {"NAME", "SECRETS", "AGE"}},
    {"Role", {"NAME", "CREATED AT"}},
    {"RoleBinding", {"NAME", "ROLE", "AGE", {"SERVICEACCOUNTS", true}}},
    {"Lease", {"NAME", "HOLDER", "AGE"}},
    {"Ingress", {"NAME", "CLASS", "HOSTS", "ADDRESS", "PORTS", "AGE"}},
    {"NetworkPolicy", {"NAME", "POD-SELECTOR", "AGE"}},
    {"Endpoints", {"NAME", "ENDPOINTS", "AGE"}},
    {"EndpointSlice", {"NAME", "ADDRESSTYPE", "PORTS", "ENDPOINTS", "AGE"}},
    {"FirmwareRollout", {"NAME", "VERSION", "IMAGE", "PHASE", "NODE", "UPDATED", "AGE", {"MESSAGE", true}}},
    {"Device", {"NAME", "DRIVER", "NODE", "ADDRESS", "PHASE", "AGE", {"CHIP", true}, {"POD", true}, {"ACTIVATION", true}, {"MESSAGE", true}}},
    {"Checkpoint", {"NAME", "POD", "ACTION", "PHASE", "NODE", "SIZE", "AGE", {"TARGET", true}, {"NEW POD", true}, {"MESSAGE", true}}},
    {"PodDisruptionBudget", {"NAME", "MIN AVAILABLE", "MAX UNAVAILABLE", "ALLOWED DISRUPTIONS", "AGE"}},
    {"HorizontalPodAutoscaler", {"NAME", "REFERENCE", "TARGETS", "MINPODS", "MAXPODS", "REPLICAS", "AGE"}},
    {"Job", {"NAME", "STATUS", "COMPLETIONS", "DURATION", "AGE", {"CONTAINERS", true}, {"IMAGES", true}, {"SELECTOR", true}}},
    {"ReplicaSet", {"NAME", "DESIRED", "CURRENT", "READY", "AGE", {"CONTAINERS", true}, {"IMAGES", true}, {"SELECTOR", true}}},
    {"StatefulSet", {"NAME", "READY", "AGE", {"CONTAINERS", true}, {"IMAGES", true}, {"SELECTOR", true}}},
    {"ControllerRevision", {"NAME", "CONTROLLER", "REVISION", "AGE"}},
    {"DaemonSet", {"NAME", "DESIRED", "CURRENT", "READY", "UP-TO-DATE", "AVAILABLE", "NODE SELECTOR", "AGE", {"CONTAINERS", true}, {"IMAGES", true}, {"SELECTOR", true}}},
    {"PersistentVolumeClaim", {"NAME", "STATUS", "VOLUME", "CAPACITY", "ACCESS MODES", "STORAGECLASS", "AGE", {"NODE", true}}},
    {"CronJob", {"NAME", "SCHEDULE", "TIMEZONE", "SUSPEND", "ACTIVE", "LAST SCHEDULE", "AGE", {"CONTAINERS", true}, {"IMAGES", true}, {"SELECTOR", true}}},
};

const Table* generic_table(std::string_view kind) {
    for (const auto& table : kGeneric) if (kind == table.kind) return &table;
    return nullptr;
}

bool write_metadata(ChunkedStreamWriter& w, const ListMetadata& meta) {
    if (!w.write("\"metadata\":{\"resourceVersion\":\"") || !w.write_uint(meta.version) || !w.write("\"")) return false;
    if (!meta.continue_token.empty() && (!w.write(",\"continue\":\"") || !w.write_escaped_json(meta.continue_token) ||
        !w.write("\",\"remainingItemCount\":") || !w.write_uint(meta.remaining))) return false;
    return w.write("}");
}

bool write_header(ChunkedStreamWriter& w, const Table& table, const ListMetadata& rv) {
    if (!w.write("{\"kind\":\"Table\",\"apiVersion\":\"meta.k8s.io/v1\",") ||
        !write_metadata(w, rv) || !w.write(",\"columnDefinitions\":[")) return false;
    bool first = true;
    for (const auto& col : table.columns) {
        if (!col.name) break;
        if ((!first && !w.write(",")) || !w.write("{\"name\":\"") || !w.write(col.name) ||
            !w.write("\",\"type\":\"string\",\"priority\":") || !w.write(col.wide ? "1}" : "0}")) return false;
        first = false;
    }
    return w.write("],\"rows\":[");
}

bool quoted(ChunkedStreamWriter& w, std::string_view value) {
    return w.write("\"") && w.write_escaped_json(value) && w.write("\"");
}

template<class Cells>
bool write_cells(ChunkedStreamWriter& w, bool first, const Cells& cells, std::string_view name, std::string_view ns) {
    if ((!first && !w.write(",")) || !w.write("{\"cells\":[")) return false;
    bool first_cell = true;
    for (const auto& cell : cells) {
        if ((!first_cell && !w.write(",")) || !quoted(w, cell)) return false;
        first_cell = false;
    }
    if (!w.write("],\"object\":{\"kind\":\"PartialObjectMetadata\",\"apiVersion\":\"meta.k8s.io/v1\",\"metadata\":{\"name\":") ||
        !quoted(w, name)) return false;
    return ns.empty() || (w.write(",\"namespace\":") && quoted(w, ns));
}

bool write_row(ChunkedStreamWriter& w, bool first, std::initializer_list<std::string_view> cells,
               std::string_view name, std::string_view ns, const std::map<std::string, std::string>& labels) {
    if (!write_cells(w, first, cells, name, ns)) return false;
    if (!labels.empty()) {
        if (!w.write(",\"labels\":{")) return false;
        bool first_label = true;
        for (const auto& kv : labels) {
            if ((!first_label && !w.write(",")) || !quoted(w, kv.first) ||
                !w.write(":") || !quoted(w, kv.second)) return false;
            first_label = false;
        }
        if (!w.write("}")) return false;
    }
    osal::Thread::yield();
    return w.write("}}}");
}

bool write_json_labels(ChunkedStreamWriter& w, const models::JsonValue* labels) {
    if (!labels || !labels->is_object() || labels->members().empty()) return true;
    if (!w.write(",\"labels\":{")) return false;
    bool first_label = true;
    for (const auto& kv : labels->members()) {
        if (!kv.second.is_string()) continue;
        if ((!first_label && !w.write(",")) || !quoted(w, kv.first) ||
            !w.write(":") || !quoted(w, kv.second.string())) return false;
        first_label = false;
    }
    return w.write("}");
}

bool write_row_json_labels(ChunkedStreamWriter& w, bool first, std::initializer_list<std::string_view> cells,
                           std::string_view name, std::string_view ns, const models::JsonValue* labels) {
    if (!write_cells(w, first, cells, name, ns)) return false;
    if (labels && labels->is_object()) {
        bool any_string = false;
        for (const auto& kv : labels->members()) {
            if (kv.second.is_string()) { any_string = true; break; }
        }
        if (any_string && !write_json_labels(w, labels)) return false;
    }
    osal::Thread::yield();
    return w.write("}}}");
}

std::string_view shown(const std::string& value, std::string_view fallback = "<none>") {
    return value.empty() ? fallback : std::string_view(value);
}

std::string_view shown_sv(std::string_view value, std::string_view fallback = "<none>") {
    return value.empty() ? fallback : value;
}

std::string_view jstr_view(const models::JsonValue* obj, std::string_view key, std::string_view fallback = {}) {
    if (!obj || !obj->is_object()) return fallback;
    const models::JsonValue* v = obj->get(key);
    return (v && v->is_string()) ? std::string_view(v->string()) : fallback;
}

} // namespace

void TableSerializer::format_age(uint64_t duration_sec, char* out_buf, size_t out_buf_len) {
    if (out_buf_len == 0) return;
    if (duration_sec == models::AGE_UNKNOWN) {
        snprintf(out_buf, out_buf_len, "<unknown>");
    } else if (duration_sec < 60) {
        snprintf(out_buf, out_buf_len, "%llus", static_cast<unsigned long long>(duration_sec));
    } else if (duration_sec < 3600) {
        snprintf(out_buf, out_buf_len, "%llum", static_cast<unsigned long long>(duration_sec / 60));
    } else if (duration_sec < 86400) {
        snprintf(out_buf, out_buf_len, "%lluh", static_cast<unsigned long long>(duration_sec / 3600));
    } else {
        snprintf(out_buf, out_buf_len, "%llud", static_cast<unsigned long long>(duration_sec / 86400));
    }
}

bool TableSerializer::write_table_header(ChunkedStreamWriter& writer, ResourceKind kind, const ListMetadata& resource_version) {
    switch (kind) {
        case ResourceKind::Node: return write_header(writer, kNodes, resource_version);
        case ResourceKind::Pod: return write_header(writer, kPods, resource_version);
        case ResourceKind::Deployment: return write_header(writer, kDeployments, resource_version);
    }
    return false;
}

bool TableSerializer::write_node_row(ChunkedStreamWriter& writer, const models::KubeNode& node, bool is_first) {
    char age[16];
    format_age(node.age_seconds, age, sizeof(age));
    return write_row(writer, is_first,
                     {node.name, node.is_ready ? "Ready" : "NotReady", shown(node.roles), age, node.version,
                      shown(node.internal_ip), shown(node.external_ip), shown(node.os_image, "<unknown>"),
                      shown(node.kernel_version, "<unknown>"), shown(node.container_runtime, "<unknown>")},
                     node.name, {}, node.labels);
}

bool TableSerializer::write_pod_row(ChunkedStreamWriter& writer, const models::KubePod& pod, bool is_first) {
    char age[16], ready[22], restarts[16];
    format_age(pod.age_seconds, age, sizeof(age));
    snprintf(ready, sizeof(ready), "%" PRIu32 "/%" PRIu32, pod.ready_containers, pod.total_containers);
    snprintf(restarts, sizeof(restarts), "%" PRIu32, pod.restart_count);
    return write_row(writer, is_first,
                     {pod.name, ready, shown(pod.status, "Pending"), restarts, age, shown(pod.ip), shown(pod.node_name),
                      "<none>", "<none>"}, pod.name, pod.namespace_name, pod.labels);
}

bool TableSerializer::write_deployment_row(ChunkedStreamWriter& writer, const models::KubeDeployment& deploy, bool is_first) {
    char age[16], ready[22], updated[16], available[16];
    format_age(deploy.age_seconds, age, sizeof(age));
    snprintf(ready, sizeof(ready), "%" PRIu32 "/%" PRIu32, deploy.ready_replicas, deploy.replicas);
    snprintf(updated, sizeof(updated), "%" PRIu32, deploy.updated_replicas);
    snprintf(available, sizeof(available), "%" PRIu32, deploy.available_replicas);
    return write_row(writer, is_first,
                     {deploy.name, ready, updated, available, age, shown(deploy.containers), shown(deploy.images),
                      shown(deploy.selector)}, deploy.name, deploy.namespace_name, deploy.labels);
}

bool TableSerializer::write_table_footer(ChunkedStreamWriter& writer) {
    if (!writer.write("]}")) return false;
    return writer.finish();
}

bool TableSerializer::serialize_nodes_table(ChunkedStreamWriter& writer,
                                           const std::vector<models::KubeNode>& nodes,
                                           const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Node, resource_version)) return false;

    for (size_t i = 0; i < nodes.size(); ++i) {
        if (!write_node_row(writer, nodes[i], i == 0)) return false;
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_pods_table(ChunkedStreamWriter& writer,
                                          const std::vector<models::KubePod>& pods,
                                          const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Pod, resource_version)) return false;

    for (size_t i = 0; i < pods.size(); ++i) {
        if (!write_pod_row(writer, pods[i], i == 0)) return false;
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_deployments_table(ChunkedStreamWriter& writer,
                                                 const std::vector<models::KubeDeployment>& deployments,
                                                 const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Deployment, resource_version)) return false;

    for (size_t i = 0; i < deployments.size(); ++i) {
        if (!write_deployment_row(writer, deployments[i], i == 0)) return false;
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_nodes_table_from_json(ChunkedStreamWriter& writer,
                                                     JsonRows node_jsons,
                                                     const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Node, resource_version)) return false;

    for (size_t i = 0; i < node_jsons.size(); ++i) {
        models::KubeNode node = models::parse_node_manifest(node_jsons[i]);
        if (!write_node_row(writer, node, i == 0)) return false;
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_pods_table_from_json(ChunkedStreamWriter& writer,
                                                    JsonRows pod_jsons,
                                                    const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Pod, resource_version)) return false;

    for (size_t i = 0; i < pod_jsons.size(); ++i) {
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(pod_jsons[i], doc, err) || !doc.is_object()) {
            models::KubePod empty;
            if (!write_pod_row(writer, empty, i == 0)) return false;
            continue;
        }
        const models::JsonValue* meta = doc.get("metadata");
        const models::JsonValue* spec = doc.get("spec");
        const models::JsonValue* st = doc.get("status");

        const std::string_view name = jstr_view(meta, "name", "");
        const std::string_view ns = jstr_view(meta, "namespace", "default");
        const uint64_t age_sec = models::age_seconds_since(jstr_view(meta, "creationTimestamp", ""));
        const bool is_deleting = models::deleting(meta);
        const models::JsonValue* labels = (meta && meta->is_object()) ? meta->get("labels") : nullptr;

        std::string_view node_name = jstr_view(spec, "nodeName", "<none>");
        uint32_t total_containers = 1;
        if (spec && spec->is_object()) {
            if (const models::JsonValue* containers = spec->get("containers"); containers && containers->is_array()) {
                total_containers = static_cast<uint32_t>(containers->items().size());
            }
        }

        std::string_view status = "Pending";
        std::string_view ip = "<none>";
        uint32_t ready_containers = 1;
        uint32_t restart_count = 0;
        if (st && st->is_object()) {
            status = jstr_view(st, "phase", "Pending");
            const models::JsonValue* cstatuses = st->get("containerStatuses");
            if (cstatuses && cstatuses->is_array()) {
                uint32_t ready_c = 0;
                uint32_t restarts = 0;
                for (const auto& cs : cstatuses->items()) {
                    if (!cs.is_object()) continue;
                    if (const models::JsonValue* state = cs.get("state")) {
                        if (const models::JsonValue* w = state->get("waiting")) {
                            const std::string_view r = jstr_view(w, "reason", "");
                            if (!r.empty()) status = r;
                        } else if (const models::JsonValue* t = state->get("terminated")) {
                            const std::string_view r = jstr_view(t, "reason", "");
                            if (!r.empty() && status != "Running") status = r;
                        }
                    }
                    if (cs.get_bool("ready", false)) ++ready_c;
                    restarts += static_cast<uint32_t>(cs.get_int("restartCount", 0));
                }
                ready_containers = ready_c;
                restart_count = restarts;
            } else {
                ready_containers = (status == "Running") ? total_containers : 0;
            }
            if (is_deleting && status != "Succeeded" && status != "Failed") status = "Terminating";
            ip = jstr_view(st, "podIP", "<none>");
        }

        char age[16], ready[22], restarts_buf[16];
        format_age(age_sec, age, sizeof(age));
        snprintf(ready, sizeof(ready), "%" PRIu32 "/%" PRIu32, ready_containers, total_containers);
        snprintf(restarts_buf, sizeof(restarts_buf), "%" PRIu32, restart_count);
        if (!write_row_json_labels(writer, i == 0,
                                   {name, ready, shown_sv(status, "Pending"), restarts_buf, age,
                                    shown_sv(ip), shown_sv(node_name), "<none>", "<none>"},
                                   name, ns, labels)) {
            return false;
        }
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_deployments_table_from_json(ChunkedStreamWriter& writer,
                                                           JsonRows deployment_jsons,
                                                           const ListMetadata& resource_version) {
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io")) return false;
    if (!write_table_header(writer, ResourceKind::Deployment, resource_version)) return false;

    for (size_t i = 0; i < deployment_jsons.size(); ++i) {
        models::KubeDeployment deploy = models::parse_deployment_manifest(deployment_jsons[i]);
        if (!write_deployment_row(writer, deploy, i == 0)) return false;
    }

    return write_table_footer(writer);
}

bool TableSerializer::serialize_list(ChunkedStreamWriter& writer, std::string_view list_kind, std::string_view api_version,
                                     JsonRows jsons, const ListMetadata& meta) {
    if (!writer.send_headers("application/json") || !writer.write("{\"kind\":") || !quoted(writer, list_kind) ||
        !writer.write(",\"apiVersion\":") || !quoted(writer, api_version) || !writer.write(",") ||
        !write_metadata(writer, meta) || !writer.write(",\"items\":[")) return false;
    bool first = true;
    for (size_t i = 0; i < jsons.size(); ++i) {
        const auto& json = jsons[i];
        if ((!first && !writer.write(",")) || !writer.write(json)) return false;
        first = false;
        osal::Thread::yield();
    }
    return writer.write("]}") && writer.finish();
}

bool TableSerializer::serialize_nodes_list_from_json(ChunkedStreamWriter& writer, const std::vector<std::string>& jsons,
                                                            const ListMetadata& rv) {
    return serialize_list(writer, "NodeList", "v1", jsons, rv);
}

bool TableSerializer::serialize_pods_list_from_json(ChunkedStreamWriter& writer, const std::vector<std::string>& jsons,
                                                            const ListMetadata& rv) {
    return serialize_list(writer, "PodList", "v1", jsons, rv);
}

bool TableSerializer::serialize_deployments_list_from_json(ChunkedStreamWriter& writer, const std::vector<std::string>& jsons,
                                                            const ListMetadata& rv) {
    return serialize_list(writer, "DeploymentList", "apps/v1", jsons, rv);
}

std::string TableSerializer::build_nodes_table_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_nodes_table_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::build_pods_table_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_pods_table_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::build_deployments_table_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_deployments_table_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::build_nodes_list_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_nodes_list_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::build_pods_list_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_pods_list_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::build_deployments_list_json(const std::vector<std::string>& jsons, const ListMetadata& rv) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_deployments_list_from_json(writer, jsons, rv);
    return out;
}

std::string TableSerializer::format_age(uint64_t duration_sec) {
    char buf[16];
    format_age(duration_sec, buf, sizeof(buf));
    return buf;
}

bool TableSerializer::has_generic_table(std::string_view kind) {
    return generic_table(kind) != nullptr;
}

static std::string autoscaler_targets(const models::JsonValue* spec, const models::JsonValue* status) {
    std::string out;
    const auto* metrics = spec ? spec->get("metrics") : nullptr;
    const auto* current = status ? status->get("currentMetrics") : nullptr;
    if (metrics) for (const auto& metric : metrics->items()) {
        const auto* resource = metric.get("resource");
        const auto* target = resource ? resource->get("target") : nullptr;
        if (!target) continue;
        const auto name = resource->get_string("name");
        const bool pct = target->get_string("type") == "Utilization";
        auto format = [pct](const models::JsonValue* obj) -> std::string {
            const auto* v = obj ? obj->get(pct ? "averageUtilization" : "averageValue") : nullptr;
            if (!v || v->is_null()) return "<unknown>";
            if (v->is_string()) return v->string();
            return v->to_string() + (pct ? "%" : "");
        };
        const models::JsonValue* observed = nullptr;
        if (current) for (const auto& item : current->items()) {
            const auto* r = item.get("resource");
            if (r && r->get_string("name") == name) observed = r->get("current");
        }
        if (!out.empty()) out += ", ";
        out += name + ": " + format(observed) + "/" + format(target);
    }
    return out.empty() ? "<none>" : out;
}

static void workload_cells(std::vector<std::string>& cells, std::string_view kind, const models::JsonValue& doc,
                           const std::string& name, const std::string& age) {
    const auto* spec = doc.get("spec");
    const auto* st = doc.get("status");
    const auto* cron = kind == "CronJob" && spec ? spec->get("jobTemplate") : nullptr;
    const auto* workload = cron ? cron->get("spec") : spec;
    const auto* tmpl = workload ? workload->get("template") : nullptr;
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    auto count = [&](const char* key) { return std::to_string(st ? st->get_int(key) : 0); };
    if (kind == "CronJob") {
        const auto* active = st ? st->get("active") : nullptr;
        const auto last = st ? st->get_string("lastScheduleTime") : "";
        cells = {name, spec ? spec->get_string("schedule") : "", spec ? spec->get_string("timeZone", "Etc/UTC") : "",
                 spec && spec->get_bool("suspend") ? "True" : "False", std::to_string(active ? active->items().size() : 0),
                 last.empty() ? "<none>" : TableSerializer::format_age(models::age_seconds_since(last)), age};
    } else if (kind == "Job") {
        std::string phase = spec && spec->get_bool("suspend") ? "Suspended" : "Running";
        std::string end;
        const auto* conditions = st ? st->get("conditions") : nullptr;
        if (conditions) {
            for (const auto& c : conditions->items()) {
                if (c.get_string("status") != "True") continue;
                const auto type = c.get_string("type");
                if (type == "Complete" || type == "Failed") {
                    phase = type;
                    end = c.get_string("lastTransitionTime");
                    break;
                }
                if (type == "FailureTarget" || type == "Suspended") phase = type;
            }
        }
        const auto start = st ? st->get_string("startTime") : "";
        std::string duration;
        if (!start.empty()) {
            if (phase == "Complete" || phase == "Failed") {
                uint64_t a, b;
                if (end.empty() && st) end = st->get_string("completionTime");
                duration = models::parse_rfc3339(start, a) && models::parse_rfc3339(end, b) && b >= a ?
                           TableSerializer::format_age((b - a) / 1000) : "<unknown>";
            } else duration = TableSerializer::format_age(models::age_seconds_since(start));
        }
        const auto total = spec && spec->get("completions") ? std::to_string(spec->get_int("completions")) :
                           spec && spec->get("parallelism") ? "1 of " + std::to_string(spec->get_int("parallelism")) : "1";
        cells = {name, phase, count("succeeded") + "/" + total, duration, age};
    } else if (kind == "StatefulSet") {
        cells = {name, count("readyReplicas") + "/" + std::to_string(spec ? spec->get_int("replicas", 1) : 1), age};
    } else if (kind == "ReplicaSet") {
        cells = {name, std::to_string(spec ? spec->get_int("replicas", 1) : 1), count("replicas"), count("readyReplicas"), age};
    } else {
        std::string nodes;
        if (const auto* selector = pod ? pod->get("nodeSelector") : nullptr) {
            for (const auto& item : selector->members()) {
                if (!nodes.empty()) nodes += ",";
                nodes += item.first + "=" + item.second.string();
            }
        }
        cells = {name, count("desiredNumberScheduled"), count("currentNumberScheduled"), count("numberReady"),
                 count("updatedNumberScheduled"), count("numberAvailable"), nodes.empty() ? "<none>" : nodes, age};
    }
    std::string containers, images;
    if (const auto* all = pod ? pod->get("containers") : nullptr) {
        for (const auto& c : all->items()) {
            if (!containers.empty()) containers += ",";
            if (!images.empty()) images += ",";
            containers += c.get_string("name");
            images += c.get_string("image");
        }
    }
    cells.push_back(std::move(containers));
    cells.push_back(std::move(images));
    cells.push_back(models::format_label_selector(workload ? workload->get("selector") : nullptr));
}

std::string TableSerializer::build_generic_table_json(std::string_view kind, const std::vector<std::string>& jsons,
                                                      const ListMetadata& resource_version) {
    std::string out;
    ChunkedStreamWriter writer(out);
    serialize_generic_table(writer, kind, jsons, resource_version);
    return out;
}

bool TableSerializer::serialize_generic_table(ChunkedStreamWriter& writer, std::string_view kind,
                                              JsonRows jsons, const ListMetadata& resource_version) {
    static constexpr Table fallback{"", {"NAME", "AGE"}};
    const auto* table = generic_table(kind);
    if (!writer.send_headers("application/json;as=Table;v=v1;g=meta.k8s.io") ||
        !write_header(writer, table ? *table : fallback, resource_version)) return false;
    bool first_row = true;
    for (size_t i = 0; i < jsons.size(); ++i) {
        const auto& json = jsons[i];
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(json, doc, err) || !doc.is_object()) continue;
        const models::JsonValue* meta = doc.get("metadata");
        std::string name = meta ? meta->get_string("name", "") : "";
        std::string ns = meta ? meta->get_string("namespace", "") : "";
        std::string age = format_age(models::age_seconds_since(meta ? meta->get_string("creationTimestamp", "") : ""));
        std::vector<std::string> cells;

        if (kind == "Event") {
            const models::JsonValue* inv = doc.get("involvedObject");
            const models::JsonValue* src = doc.get("source");
            std::string last = doc.get_string("lastTimestamp", doc.get_string("eventTime", ""));
            std::string first = doc.get_string("firstTimestamp", last);
            std::string object = inv ? (inv->get_string("kind", "") + "/" + inv->get_string("name", "")) : "";
            std::string kind_lower = object;
            for (auto& c : kind_lower) { if (c == '/') break; c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
            std::string source = doc.get_string("reportingComponent", src ? src->get_string("component", "") : "");
            std::string host = doc.get_string("reportingInstance", src ? src->get_string("host", "") : "");
            if (!host.empty()) source += ", " + host;
            cells = {format_age(models::age_seconds_since(last)), doc.get_string("type", ""), doc.get_string("reason", ""), kind_lower,
                     inv ? inv->get_string("fieldPath", "") : "", source, doc.get_string("message", ""),
                     format_age(models::age_seconds_since(first)), std::to_string(doc.get_int("count", 1)), name};
        } else if (kind == "Namespace") {
            const models::JsonValue* st = doc.get("status");
            cells = {name, st ? st->get_string("phase", "") : "", age};
        } else if (kind == "LimitRange") {
            cells = {name, meta ? meta->get_string("creationTimestamp") : ""};
        } else if (kind == "ResourceQuota") {
            const auto* status = doc.get("status");
            const auto* hard = status ? status->get("hard") : nullptr;
            const auto* used = status ? status->get("used") : nullptr;
            cells = {name, "", "", age};
            if (hard && used) {
                std::vector<std::string_view> resources;
                for (const auto& entry : hard->members()) resources.push_back(entry.first);
                std::sort(resources.begin(), resources.end());
                for (const auto& resource : resources) {
                    auto& column = cells[resource.rfind("limits.", 0) == 0 ? 2 : 1];
                    if (!column.empty()) column += ", ";
                    column += resource;
                    column += ": ";
                    column += used->get_string(resource, "0");
                    column += "/";
                    column += hard->get_string(resource);
                }
            }
        } else if (kind == "Service") {
            const models::JsonValue* spec = doc.get("spec");
            std::string type = spec ? spec->get_string("type", "ClusterIP") : "ClusterIP";
            std::string cluster_ip = spec ? spec->get_string("clusterIP", "") : "";
            if (cluster_ip.empty()) cluster_ip = "<none>";
            std::string ports;
            std::string selector;
            if (spec) {
                const models::JsonValue* pl = spec->get("ports");
                if (pl && pl->is_array()) {
                    for (const auto& p : pl->items()) {
                        if (!ports.empty()) ports += ",";
                        ports += std::to_string(p.get_int("port", 0));
                        int64_t np = p.get_int("nodePort", 0);
                        if (np) ports += ":" + std::to_string(np);
                        ports += "/" + p.get_string("protocol", "TCP");
                    }
                }
                const models::JsonValue* sel = spec->get("selector");
                if (sel && sel->is_object()) {
                    for (const auto& kv : sel->members()) {
                        if (!selector.empty()) selector += ",";
                        selector += kv.first + "=" + (kv.second.is_string() ? kv.second.string() : "");
                    }
                }
            }
            cells = {name, type, cluster_ip, "<none>", ports.empty() ? "<none>" : ports, age, selector.empty() ? "<none>" : selector};
        } else if (kind == "PersistentVolumeClaim") {
            const auto* spec = doc.get("spec");
            const auto* status = doc.get("status");
            const auto* cap = status ? status->get("capacity") : nullptr;
            const auto phase = models::claim_deleting(doc) ? "Terminating" : status ? status->get_string("phase") : "Pending";
            models::ClaimSpec claim;
            claim.parse(doc);
            cells = {name, phase, spec ? spec->get_string("volumeName") : "", cap ? cap->get_string("storage") : "",
                     cap ? (claim.single_pod ? "RWOP" : "RWO") : "", spec ? spec->get_string("storageClassName") : "", age,
                     models::volume_annotation(doc, models::kSelectedNode)};
        } else if (kind == "ServiceAccount") {
            cells = {name, "0", age};
        } else if (kind == "Role") {
            cells = {name, meta ? meta->get_string("creationTimestamp", "<unknown>") : "<unknown>"};
        } else if (kind == "RoleBinding") {
            const auto* role = doc.get("roleRef");
            std::string accounts;
            if (const auto* subjects = doc.get("subjects")) {
                for (const auto& s : subjects->items()) {
                    if (!accounts.empty()) accounts += ", ";
                    const auto subject_ns = s.get_string("namespace");
                    accounts += (subject_ns.empty() ? ns : subject_ns) + "/" + s.get_string("name");
                }
            }
            cells = {name, role ? "Role/" + role->get_string("name") : "", age, accounts};
        } else if (kind == "ConfigMap" || kind == "Secret") {
            size_t n = 0;
            const models::JsonValue* data = doc.get("data");
            if (data && data->is_object()) n += data->members().size();
            const models::JsonValue* bdata = doc.get("binaryData");
            if (bdata && bdata->is_object()) n += bdata->members().size();
            const models::JsonValue* sdata = doc.get("stringData");
            if (sdata && sdata->is_object()) n += sdata->members().size();
            if (kind == "Secret") cells = {name, doc.get_string("type", "Opaque"), std::to_string(n), age};
            else cells = {name, std::to_string(n), age};
        } else if (kind == "Lease") {
            const models::JsonValue* spec = doc.get("spec");
            cells = {name, spec ? spec->get_string("holderIdentity", "") : "", age};
        } else if (kind == "Ingress") {
            // Same cells as kubectl's printer: hosts of the rules ("*" for a
            // rule without one), status.loadBalancer addresses, 80 or 80, 443 with TLS
            const models::JsonValue* spec = doc.get("spec");
            std::string cls = spec ? spec->get_string("ingressClassName", "") : "";
            std::string hosts;
            bool tls = false;
            if (spec) {
                const models::JsonValue* rules = spec->get("rules");
                if (rules && rules->is_array()) {
                    for (const auto& r : rules->items()) {
                        std::string h = r.get_string("host", "");
                        if (h.empty()) h = "*";
                        if (!hosts.empty()) hosts += ",";
                        hosts += h;
                    }
                }
                const models::JsonValue* t = spec->get("tls");
                tls = t && t->is_array() && !t->items().empty();
            }
            std::string address;
            if (const models::JsonValue* st = doc.get("status")) {
                const models::JsonValue* lb = st->get("loadBalancer");
                const models::JsonValue* list = lb ? lb->get("ingress") : nullptr;
                if (list && list->is_array()) {
                    for (const auto& a : list->items()) {
                        std::string v = a.get_string("ip", a.get_string("hostname", ""));
                        if (v.empty()) continue;
                        if (!address.empty()) address += ",";
                        address += v;
                    }
                }
            }
            cells = {name, cls.empty() ? "<none>" : cls, hosts.empty() ? "*" : hosts, address, tls ? "80, 443" : "80", age};
        } else if (kind == "NetworkPolicy") {
            const models::JsonValue* spec = doc.get("spec");
            cells = {name, models::format_label_selector(spec ? spec->get("podSelector") : nullptr), age};
        } else if (kind == "ControllerRevision") {
            std::string controller = "<none>";
            if (const auto* refs = meta ? meta->get("ownerReferences") : nullptr) {
                for (const auto& ref : refs->items()) {
                    if (!ref.get_bool("controller")) continue;
                    controller = ref.get_string("kind") + "/" + ref.get_string("name");
                    break;
                }
            }
            cells = {name, controller, std::to_string(doc.get_int("revision")), age};
        } else if (kind == "Job" || kind == "DaemonSet" || kind == "ReplicaSet" || kind == "CronJob" || kind == "StatefulSet") {
            workload_cells(cells, kind, doc, name, age);
        } else if (kind == "HorizontalPodAutoscaler") {
            const auto* spec = doc.get("spec");
            const auto* st = doc.get("status");
            const auto* ref = spec ? spec->get("scaleTargetRef") : nullptr;
            cells = {name, ref ? ref->get_string("kind") + "/" + ref->get_string("name") : "<none>",
                     autoscaler_targets(spec, st), std::to_string(spec ? spec->get_int("minReplicas", 1) : 1),
                     std::to_string(spec ? spec->get_int("maxReplicas") : 0),
                     std::to_string(st ? st->get_int("currentReplicas") : 0), age};
        } else if (kind == "PodDisruptionBudget") {
            const auto* spec = doc.get("spec");
            const auto* st = doc.get("status");
            auto target = [&](const char* field) {
                const auto* v = spec ? spec->get(field) : nullptr;
                if (!v || v->is_null()) return std::string("N/A");
                return v->is_string() ? v->string() : v->to_string();
            };
            cells = {name, target("minAvailable"), target("maxUnavailable"),
                     std::to_string(st ? st->get_int("disruptionsAllowed") : 0), age};
        } else if (kind == "FirmwareRollout") {
            const models::JsonValue* spec = doc.get("spec");
            const models::JsonValue* st = doc.get("status");
            const std::string sha = spec ? spec->get_string("sha256", "") : "";
            auto field = [&](const char* key) {
                const std::string v = st ? st->get_string(key, "") : "";
                return v.empty() ? std::string("<none>") : v;
            };
            const std::string updated = st ? std::to_string(st->get_int("updatedNodes", 0)) + "/" + std::to_string(st->get_int("totalNodes", 0))
                                           : std::string("0/0");
            cells = {name, field("version"), sha.substr(0, 12), st ? st->get_string("phase", "Pending") : "Pending", field("node"),
                     updated, age, st ? st->get_string("message", "") : ""};
        } else if (kind == "Device") {
            // ADDRESS: where the part is wired (i2c0/0x70:2/0x77, gpio 4), <none> for a part inside the chip
            const models::JsonValue* spec = doc.get("spec");
            const models::JsonValue* st = doc.get("status");
            models::DeviceSpec ds;
            std::string why, address = "<none>", activation = "<none>";
            if (models::parse_device_spec(spec, ds, why)) {
                activation = ds.activation == models::DeviceActivation::Always ? "Always" : "OnDemand";
                if (ds.has_i2c) {
                    address = models::i2c_location_text(ds.i2c);
                } else if (!ds.pins.empty()) {
                    address.clear();
                    for (const auto& p : ds.pins) address += (address.empty() ? "gpio " : ",") + std::to_string(p.second);
                }
            }
            auto field = [&](const char* key, const std::string& fallback) {
                const std::string v = st ? st->get_string(key, "") : "";
                return v.empty() ? fallback : v;
            };
            const std::string node = field("nodeName", spec ? spec->get_string("nodeName", "") : "");
            cells = {name, spec ? spec->get_string("driver", "") : "", node.empty() ? "<none>" : node, address, field("phase", "Pending"), age,
                     field("chip", "<none>"), field("podName", "<none>"), activation, field("message", "")};
        } else if (kind == "Checkpoint") {
            const models::JsonValue* spec = doc.get("spec");
            const models::JsonValue* st = doc.get("status");
            auto field = [&](const char* key, const char* fallback) {
                const std::string v = st ? st->get_string(key, "") : "";
                return v.empty() ? std::string(fallback) : v;
            };
            // SIZE in KiB, as kubectl prints quantities
            const int64_t bytes = st ? st->get_int("sizeBytes", 0) : 0;
            const std::string size = bytes > 0 ? std::to_string((bytes + 1023) / 1024) + "Ki" : "<none>";
            cells = {name, spec ? spec->get_string("podName", "") : "", spec ? spec->get_string("action", "Save") : "Save",
                     field("phase", "Pending"), field("nodeName", "<none>"), size, age, field("targetNode", "<none>"),
                     field("newPodName", "<none>"), field("message", "")};
        } else if (kind == "Endpoints" || kind == "EndpointSlice") {
            // kubectl's printers: the first three endpoints, then "+ N more..."
            std::vector<std::string> eps;
            std::string ports;
            if (kind == "Endpoints") {
                if (const models::JsonValue* subsets = doc.get("subsets"); subsets && subsets->is_array()) {
                    for (const auto& sub : subsets->items()) {
                        const models::JsonValue* addrs = sub.get("addresses");
                        const models::JsonValue* pl = sub.get("ports");
                        if (!addrs || !addrs->is_array()) continue;
                        for (const auto& a : addrs->items()) {
                            if (pl && pl->is_array() && !pl->items().empty()) {
                                for (const auto& p : pl->items()) eps.push_back(a.get_string("ip", "") + ":" + std::to_string(p.get_int("port", 0)));
                            } else {
                                eps.push_back(a.get_string("ip", ""));
                            }
                        }
                    }
                }
            } else {
                if (const models::JsonValue* pl = doc.get("ports"); pl && pl->is_array()) {
                    for (const auto& p : pl->items()) {
                        if (!ports.empty()) ports += ",";
                        ports += std::to_string(p.get_int("port", 0));
                    }
                }
                if (const models::JsonValue* el = doc.get("endpoints"); el && el->is_array()) {
                    for (const auto& e : el->items()) {
                        const models::JsonValue* addrs = e.get("addresses");
                        if (addrs && addrs->is_array()) for (const auto& a : addrs->items()) if (a.is_string()) eps.push_back(a.string());
                    }
                }
            }
            std::string list;
            for (size_t k = 0; k < eps.size() && k < 3; ++k) list += (k ? "," : "") + eps[k];
            if (eps.size() > 3) list += " + " + std::to_string(eps.size() - 3) + " more...";
            if (list.empty()) list = "<none>";
            if (kind == "Endpoints") cells = {name, list, age};
            else cells = {name, doc.get_string("addressType", ""), ports.empty() ? "<unset>" : ports, list, age};
        } else {
            cells = {name, age};
        }

        if (!write_cells(writer, first_row, cells, name, ns)) return false;
        if (const auto* labels = meta ? meta->get("labels") : nullptr; labels && labels->is_object() && !labels->members().empty()) {
            if (!writer.write(",\"labels\":{")) return false;
            bool first_label = true;
            for (const auto& kv : labels->members()) {
                if ((!first_label && !writer.write(",")) || !quoted(writer, kv.first) || !writer.write(":")) return false;
                if (kv.second.is_string()) {
                    if (!quoted(writer, kv.second.string())) return false;
                } else {
                    if (!writer.write(kv.second.to_string())) return false;
                }
                first_label = false;
            }
            if (!writer.write("}")) return false;
        }
        if (!writer.write("}}}")) return false;
        first_row = false;
        osal::Thread::yield();
    }
    return write_table_footer(writer);
}

} // namespace kube32::api
