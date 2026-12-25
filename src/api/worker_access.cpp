#include "api/worker_access.hpp"

#include "api/route_handler.hpp"
#include "api/selectors.hpp"
#include "models/device.hpp"
#include "models/firmware.hpp"
#include "models/json_view.hpp"
#include "models/kube_models.hpp"
#include "models/label_selector.hpp"
#include "models/migration.hpp"
#include "models/peripherals.hpp"
#include "models/volume.hpp"
#include "net/kubelet_endpoint.hpp"

#include <algorithm>

namespace kube32::api {
namespace {

using models::JsonValue;
using storage::Store;
using Cat = RouteCategory;
using Keys = std::initializer_list<std::string_view>;

bool one_of(std::string_view key, Keys allowed) {
    return std::find(allowed.begin(), allowed.end(), key) != allowed.end();
}

// Check every member, including duplicate spellings of a key. A JSON merge
// must never apply a second value that the admission check didn't inspect.
bool only(const JsonValue* value, Keys allowed) {
    if (!value || !value->is_object()) return false;
    for (const auto& [key, v] : value->members())
        if (!one_of(key, allowed) || value->get(key) != &v) return false;
    return true;
}

bool path_component(std::string_view s) {
    return !s.empty() && s.size() <= 253 && s != "." && s != ".." && s.find_first_of("/%?#") == std::string_view::npos &&
           std::none_of(s.begin(), s.end(), [](unsigned char c) { return c <= 32 || c == 127; });
}

bool worker_label(std::string_view key) {
    return key.rfind("i2c.kube32.io/", 0) == 0 ||
           one_of(key, {"kube32.io/board", "kube32.io/chip", "kube32.io/maturity", models::kLabelSimulator,
                        "kubernetes.io/hostname", "kubernetes.io/arch", "kubernetes.io/os",
                        "node-role.kubernetes.io/worker"});
}

bool worker_annotation(std::string_view key) {
    return one_of(key, {net::kKubeletCa, models::kFreePeripherals, "kube32.io/memory-free", "kube32.io/heap-free",
                       "kube32.io/psram-free", "kube32.io/system-reserved", "kube32.io/interp-mops",
                       "kube32.io/interp-check", models::kAnnotationI2cDevices, "kube32.io/sd-capacity",
                       "kube32.io/sd-free", models::kStorageMedium, models::kStorageCapacity, models::kStorageFree,
                       models::kAnnotationFirmwareVersion, models::kAnnotationFirmwareSha256, models::kAnnotationFirmwareSlot,
                       models::kAnnotationFirmwareSlotBytes, models::kAnnotationFirmwareChip,
                       models::kAnnotationFirmwareState, models::kAnnotationFirmwareFailed});
}

bool node_map(const JsonValue* map, bool labels) {
    if (!map) return true;
    if (!map->is_object()) return false;
    for (const auto& [key, value] : map->members()) {
        if (!(value.is_string() || value.is_null()) || map->get(key) != &value) return false;
        if (!(labels ? worker_label(key) : worker_annotation(key))) return false;
    }
    return true;
}

bool lease_write(const std::string& node, const HttpRequest& req) {
    JsonValue doc;
    std::string error;
    if (!models::parse_json(req.body, doc, error) || !only(&doc, {"kind", "apiVersion", "metadata", "spec"})) return false;
    const auto* meta = doc.get("metadata");
    const auto* spec = doc.get("spec");
    if (!only(meta, {"name", "namespace"}) || meta->get_string("name") != node ||
        meta->get_string("namespace") != "kube-node-lease" ||
        !only(spec, {"holderIdentity", "leaseDurationSeconds", "renewTime"}) ||
        spec->get_string("holderIdentity") != node) return false;
    const auto seconds = spec->get_int("leaseDurationSeconds");
    return seconds > 0 && seconds <= 300;
}

bool kubelet_event(Store& store, const HttpRequest& req, std::string_view ns, const WorkerIdentity& worker) {
    JsonValue doc, pod;
    std::string error, raw;
    if (!models::parse_json(req.body, doc, error) ||
        !only(&doc, {"kind", "apiVersion", "metadata", "involvedObject", "reason", "message",
                     "type", "reportingComponent", "reportingInstance", "source"})) return false;
    const auto* ref = doc.get("involvedObject");
    const auto* meta = doc.get("metadata");
    const auto* source = doc.get("source");
    if (!only(ref, {"apiVersion", "kind", "namespace", "name", "uid"}) ||
        !only(meta, {"namespace"}) || meta->get_string("namespace") != ns ||
        doc.get_string("reportingComponent") != "kubelet" || doc.get_string("reportingInstance") != worker.name ||
        !only(source, {"component", "host"}) || source->get_string("host") != worker.name ||
        source->get_string("component") != "kubelet") return false;
    const auto name = ref->get_string("name");
    if (ref->get_string("kind") == "Node") {
        // FirmwareAgent emits Events about its own boot and OTA lifecycle.
        if (ns != "default" || name != worker.name || ref->get("namespace") || ref->get("uid") ||
            !store.get("/registry/nodes/" + name, raw).ok()) return false;
        const auto meta = models::member_view(raw, "metadata");
        const auto annotations = models::member_view(meta, "annotations");
        return models::member_view(annotations, net::kWorkerCredential) == "\"" + worker.binding + "\"";
    }
    if (ref->get_string("kind") != "Pod" || ref->get_string("namespace") != ns) return false;
    if (!path_component(name) || !store.get("/registry/pods/" + std::string(ns) + "/" + name, raw).ok() ||
        !models::parse_json(raw, pod, error) || !worker.assigned(pod)) return false;
    const auto* identity = pod.get("metadata");
    return identity && !ref->get_string("uid").empty() && ref->get_string("uid") == identity->get_string("uid");
}

bool references_env(const JsonValue& pod, bool secret, std::string_view name) {
    const auto* spec = pod.get("spec");
    const auto* containers = spec ? spec->get("containers") : nullptr;
    if (!containers) return false;
    for (const auto& c : containers->items()) {
        if (auto* sources = c.get("envFrom")) {
            for (const auto& source : sources->items()) {
                const auto* ref = source.get(secret ? "secretRef" : "configMapRef");
                if (ref && ref->get_string("name") == name) return true;
            }
        }
        if (auto* env = c.get("env")) {
            for (const auto& var : env->items()) {
                const auto* from = var.get("valueFrom");
                const auto* ref = from ? from->get(secret ? "secretKeyRef" : "configMapKeyRef") : nullptr;
                if (ref && ref->get_string("name") == name) return true;
            }
        }
    }
    return false;
}

// Only cold paths (module pull, environment expansion, checkpoint restore)
// pay for a reference scan. Read at most one Pod at a time and discard
// unassigned Pods without constructing a JSON tree.
bool referenced(Store& store, const WorkerIdentity& worker, Cat category, std::string_view ns, std::string_view name) {
    if (!path_component(name)) return false;
    std::string prefix = "/registry/pods/";
    if (!ns.empty()) prefix.append(ns).push_back('/');
    const auto assigned = "\"" + worker.name + "\"";
    bool allowed = false;
    auto result = store.visit(prefix, [&](const std::string&, const std::string& raw) {
        if (models::member_view(models::member_view(raw, "spec"), "nodeName") != assigned) return true;
        JsonValue pod;
        std::string error;
        if (!models::parse_json(raw, pod, error) || !worker.assigned(pod)) return true;
        if (category == Cat::SecretItem || category == Cat::ConfigMapItem)
            allowed = references_env(pod, category == Cat::SecretItem, name);
        else {
            const auto* meta = pod.get("metadata");
            const auto* annotations = meta ? meta->get("annotations") : nullptr;
            const char* key = category == Cat::WasmImage ? "kube32.io/wasm-sha256" : models::kAnnotationRestoreFrom;
            allowed = annotations && annotations->get_string(key) == name;
        }
        return !allowed;
    });
    return result.ok() && allowed;
}

} // namespace

bool WorkerIdentity::assigned(const JsonValue& pod) const {
    const auto* spec = pod.get("spec");
    return spec && !name.empty() && spec->get_string("nodeName") == name;
}

// A worker forwards HTTPS calls and wakes idle drivers on behalf of a
// particular Pod. Check its current assignment and capabilities here too.
bool worker_service_caller(const JsonValue& pod, std::string_view node) {
    const auto* spec = pod.get("spec");
    if (!spec || node.empty() || spec->get_string("nodeName") != node || models::deleting(pod.get("metadata"))) return false;
    const auto* containers = spec->get("containers");
    if (!containers) return false;
    for (const auto& c : containers->items()) {
        const auto* security = c.get("securityContext");
        const auto* capabilities = security ? security->get("capabilities") : nullptr;
        const auto* add = capabilities ? capabilities->get("add") : nullptr;
        if (!add) continue;
        for (const auto& cap : add->items())
            if (cap.is_string() && cap.string() == "SERVICE_CALL") return true;
    }
    return false;
}

bool WorkerIdentity::admit_status(const JsonValue& input) const {
    if (!only(&input, {"metadata", "status"})) return false;
    const auto* meta = input.get("metadata");
    if (!only(meta, {"uid", "annotations"}) || meta->get_string("uid").empty()) return false;
    const auto* annotations = meta->get("annotations");
    if (annotations && !only(annotations, {models::kAnnotationNeeds})) return false;
    const auto* status = input.get("status");
    return status ? status->is_object() : annotations != nullptr;
}

bool WorkerIdentity::can_restore(Store& store, const std::string& key) const {
    auto at = key.find('/');
    return at != std::string::npos && models::valid_namespace_name(std::string_view(key).substr(0, at)) &&
           referenced(store, *this, Cat::CheckpointItem, std::string_view(key).substr(0, at), std::string_view(key).substr(at + 1));
}

HttpResponse WorkerIdentity::network_peer(Store& store, const HttpRequest& req, const RouteMatch& route) const {
    // NetworkPolicy decisions need peer labels and named ports, never its
    // environment, command line, annotations, module bytes or status.
    const bool pod = route.category == Cat::PodsNsCollection;
    std::string name(route.resource_name);
    if (pod) {
        std::string selector;
        constexpr std::string_view prefix = "metadata.name=";
        if (!query_param(req.query_string, "fieldSelector", selector) || selector.rfind(prefix, 0) != 0)
            return RouteHandler::make_status(403, "Forbidden", "Expected a named peer");
        name = selector.substr(prefix.size());
    }
    if (!path_component(name)) return RouteHandler::make_status(400, "BadRequest", "Invalid peer name");
    const auto key = pod ? "/registry/pods/" + std::string(route.namespace_name) + "/" + name :
                           "/registry/namespaces/" + name;
    std::string raw, error;
    JsonValue doc;
    HttpResponse response;
    auto read = store.get(key, raw);
    if (read.code == storage::StatusCode::NotFound) {
        if (!pod) return RouteHandler::make_status(404, "NotFound", "No such namespace");
        response.body = R"({"kind":"PodList","apiVersion":"v1","items":[]})";
        return response;
    }
    if (!read.ok() || !models::parse_json(raw, doc, error))
        return RouteHandler::make_status(503, "ServiceUnavailable", "Cannot read network peer");

    JsonValue out, metadata;
    metadata.set("name", models::jstr(name));
    if (const auto* meta = doc.get("metadata")) {
        if (auto* labels = meta->get("labels")) metadata.set("labels", *labels);
    }
    if (pod) metadata.set("namespace", models::jstr(route.namespace_name));
    out.set("metadata", std::move(metadata));
    out.set("apiVersion", models::jstr("v1"));
    out.set("kind", models::jstr(pod ? "Pod" : "Namespace"));
    if (!pod) {
        response.body = out.to_string();
        return response;
    }
    JsonValue spec, containers(models::JsonType::Array);
    auto* source = doc.get_mut("spec");
    if (auto* cs = source ? source->get_mut("containers") : nullptr; cs && cs->is_array()) {
        for (auto& container : cs->mutable_items()) {
            if (auto* ports = container.get_mut("ports"); ports && ports->is_array()) {
                JsonValue projected;
                projected.set("ports", std::move(*ports));
                containers.mutable_items().push_back(std::move(projected));
            }
        }
    }
    spec.set("containers", std::move(containers));
    out.set("spec", std::move(spec));
    response.body = R"({"kind":"PodList","apiVersion":"v1","items":[)" + out.to_string() + "]}";
    return response;
}

bool WorkerIdentity::admit_node(JsonValue& input, const JsonValue* current) const {
    if (!only(&input, {"apiVersion", "kind", "metadata", "status"})) return false;
    if (const auto* status = input.get("status"); status && !status->is_object()) return false;
    auto* meta = input.get_mut("metadata");
    if (meta && (!only(meta, {"name", "labels", "annotations"}) ||
                 (meta->get("name") && meta->get_string("name") != name))) return false;
    const auto* labels = meta ? meta->get("labels") : nullptr;
    auto* annotations = meta ? meta->get_mut("annotations") : nullptr;
    if (!node_map(labels, true) || !node_map(annotations, false)) return false;
    if (labels && labels->get("kubernetes.io/hostname") && labels->get_string("kubernetes.io/hostname") != name)
        return false;
    const auto* prior = current ? current->get("metadata") : nullptr;
    const auto* prior_labels = prior ? prior->get("labels") : nullptr;
    if (prior_labels && (prior_labels->get("node-role.kubernetes.io/control-plane") ||
                         prior_labels->get("node-role.kubernetes.io/master"))) return false;
    const auto* ca = annotations ? annotations->get(net::kKubeletCa) : nullptr;
    if (ca) {
        if (!ca->is_string() || ca->string().empty() || ca->string().size() >= 4096 ||
            meta->get_string("name") != name || !labels || !labels->get("node-role.kubernetes.io/worker") ||
            !input.get("status") || !input.get("status")->is_object()) return false;
        annotations->set(net::kWorkerCredential, models::jstr(binding));
        return true;
    }
    // A regular heartbeat cannot take over a pre-existing Node. An
    // enrollment or rotation requires a new full registration first.
    const auto* old = prior ? prior->get("annotations") : nullptr;
    return old && old->get_string(net::kWorkerCredential) == binding;
}

bool WorkerIdentity::permits(Store& store, const HttpRequest& req, const RouteMatch& route) const {
    const auto ns = route.namespace_name;
    const auto resource = route.resource_name;
    std::string value;
    if (name.empty() || binding.empty() || !req.tls || req.impersonating || query_flag(req.query_string, "watch") ||
        query_param(req.query_string, "resourceVersion", value) || query_param(req.query_string, "continue", value) ||
        (!ns.empty() && !models::valid_namespace_name(ns)) || (!resource.empty() && !path_component(resource)))
        return false;
    const auto method = req.method;
    const bool read = method == HttpMethod::Get;
    const bool post = method == HttpMethod::Post;
    switch (route.category) {
        case Cat::NodesCollection: return post;  // admit_node checks the body
        case Cat::NodeItem: return resource == name && (read || method == HttpMethod::Patch);
        case Cat::LeasesNsCollection:
        case Cat::LeaseItem:
            return ns == "kube-node-lease" &&
                   ((post && resource.empty()) || (method == HttpMethod::Put && resource == name)) && lease_write(name, req);
        case Cat::MetricsNodeItem: return post && resource == name;
        case Cat::PodsClusterCollection:
            return read && query_param(req.query_string, "fieldSelector", value) && value == "spec.nodeName=" + name;
        case Cat::PodsNsCollection:
            // The NetworkPolicy resolver gets labels and named ports only.
            return read && !ns.empty() && query_param(req.query_string, "fieldSelector", value) &&
                   value.rfind("metadata.name=", 0) == 0;
        case Cat::PodItem:
            return read || (method == HttpMethod::Delete && query_param(req.query_string, "nodeName", value) && value == name);
        case Cat::PodStatus:
            return method == HttpMethod::Patch && query_param(req.query_string, "nodeName", value) && value == name;
        case Cat::PodLog: return post;
        case Cat::EventsCollection: return post && !ns.empty() && kubelet_event(store, req, ns, *this);
        case Cat::DeviceActivate: {
            if (!post || ns.empty() || !query_param(req.query_string, "pod", value) ||
                value.compare(0, ns.size(), ns) != 0 || value.size() <= ns.size() || value[ns.size()] != '/' ||
                !path_component(std::string_view(value).substr(ns.size() + 1))) return false;
            std::string raw, error;
            JsonValue pod;
            return store.get("/registry/pods/" + value, raw).ok() && models::parse_json(raw, pod, error) &&
                   worker_service_caller(pod, name);
        }
        case Cat::ConfigMapItem:
        case Cat::SecretItem: return read && !ns.empty() && referenced(store, *this, route.category, ns, resource);
        case Cat::WasmImage: return read && referenced(store, *this, route.category, {}, resource);
        case Cat::NamespaceItem: return read;
        case Cat::ServiceItem:
        case Cat::ServicesNsCollection:
        case Cat::EndpointsItem:
        case Cat::EndpointsCollection:
        case Cat::NetworkPoliciesCollection: return read && !ns.empty();
        default: return false;
    }
}

} // namespace kube32::api
