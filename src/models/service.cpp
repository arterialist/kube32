#include "models/service.hpp"
#include "models/availability.hpp"
#include "models/label_selector.hpp"
#include "storage/store.hpp"

#include <algorithm>
#include <charconv>

namespace kube32::models {
namespace {

uint16_t port_number(int64_t value) {
    return value > 0 && value <= 65535 ? static_cast<uint16_t>(value) : 0;
}

bool selected(const ServiceInfo& svc, const std::string& ns, const JsonValue* labels) {
    if (svc.ns != ns || !labels || svc.selector.empty()) return false;
    for (const auto& kv : svc.selector) {
        const auto* value = labels->get(kv.first);
        if (!value || !value->is_string() || value->string() != kv.second) return false;
    }
    return true;
}

} // namespace

uint16_t ServicePort::target(const EndpointPod& pod) const {
    if (target_name.empty()) return target_number;
    for (const auto& p : pod.named_ports) if (p.first == target_name) return p.second;
    return 0;
}

void ServiceIndex::add_service(const std::string& json) {
    JsonValue doc;
    std::string err;
    if (!parse_json(json, doc, err)) return;
    const auto* meta = doc.get("metadata");
    const auto* spec = doc.get("spec");
    if (!meta || meta->get_string("name").empty()) return;
    auto& svc = services.emplace_back();
    svc.ns = meta->get_string("namespace", "default");
    svc.name = meta->get_string("name");
    if (view_ != ServiceView::Traffic) {
        svc.uid = meta->get_string("uid");
        svc.created = meta->get_string("creationTimestamp");
        if (const auto* labels = meta->get("labels"); labels && labels->is_object()) svc.labels = *labels;
    }
    if (!spec) return;
    svc.headless = spec->get_string("clusterIP") == "None";
    if (const auto* selector = spec->get("selector")) {
        for (const auto& kv : selector->members()) {
            // An invalid term must never widen a selector.
            if (!kv.second.is_string()) { svc.selector.clear(); break; }
            svc.selector.emplace_back(kv.first, kv.second.string());
        }
    }
    const auto* ports = spec->get("ports");
    if (!ports) return;
    for (const auto& p : ports->items()) {
        auto& port = svc.ports.emplace_back();
        port.name = p.get_string("name");
        port.protocol = p.get_string("protocol", "TCP");
        port.port = port_number(p.get_int("port"));
        const auto* tp = p.get("targetPort");
        if (!tp || tp->is_null()) port.target_number = port.port;
        else if (tp->is_number()) port.target_number = port_number(p.get_int("targetPort"));
        else if (tp->is_string()) {
            const auto& v = tp->string();
            const auto* end = v.data() + v.size();
            uint16_t number = 0;
            const auto r = std::from_chars(v.data(), end, number);
            if (r.ptr == end && r.ec == std::errc{}) port.target_number = number;
            else port.target_name = v;
        }
    }
}

void ServiceIndex::add_node(const std::string& json) {
    JsonValue doc;
    std::string err;
    if (!parse_json(json, doc, err)) return;
    const auto* meta = doc.get("metadata");
    const uint16_t port = node_pod_port(doc);
    if (meta && port) node_ports_[meta->get_string("name")] = port;
}

void ServiceIndex::add_device(const std::string& json) {
    append_on_demand_driver(json, drivers);
}

void ServiceIndex::add_pod(const std::string& json) {
    if (view_ == ServiceView::Traffic && json.find("\"Running\"") == std::string::npos) return;
    JsonValue doc;
    std::string err;
    if (!parse_json(json, doc, err)) return;
    const auto* meta = doc.get("metadata");
    const auto* st = doc.get("status");
    if (!meta || !st) return;
    const bool terminating = deleting(meta);
    const bool ready = pod_ready_condition(doc) != nullptr;
    if (view_ == ServiceView::Traffic && (terminating || !ready)) return;
    const auto ns = meta->get_string("namespace", "default");
    const auto* labels = meta->get("labels");
    EndpointPod* pod = nullptr;
    for (auto& svc : services) {
        if (!selected(svc, ns, labels)) continue;
        if (!pod) {
            const auto ip = st->get_string("podIP");
            if ((ip.empty() && view_ != ServiceView::Traffic) || meta->get_string("name").empty()) return;
            pod = &pods_.emplace_back();
            pod->ns = ns;
            pod->name = meta->get_string("name");
            if (view_ != ServiceView::Traffic) pod->uid = meta->get_string("uid");
            pod->ip = ip;
            pod->ready = ready;
            pod->terminating = terminating;
        }
        svc.pods.push_back(pod);
    }
    if (!pod) return;
    const auto* spec = doc.get("spec");
    if (!spec) return;
    pod->node = spec->get_string("nodeName");
    if (const auto* host = spec->get("hostname"); host && valid_namespace_name(host->string())) {
        pod->hostname = host->string();
        pod->subdomain = spec->get_string("subdomain");
    }
    const auto it = node_ports_.find(pod->node);
    if (it != node_ports_.end()) pod->node_port = it->second;
    const auto* containers = spec->get("containers");
    if (!containers) return;
    for (const auto& c : containers->items()) {
        const auto* ports = c.get("ports");
        if (!ports) continue;
        for (const auto& p : ports->items()) {
            const auto name = p.get_string("name");
            const auto port = port_number(p.get_int("containerPort"));
            if (!name.empty() && port) pod->named_ports.emplace_back(name, port);
        }
    }
}

void ServiceIndex::sort_pods() {
    for (auto& svc : services) {
        std::sort(svc.pods.begin(), svc.pods.end(), [](const EndpointPod* a, const EndpointPod* b) {
            return a->name < b->name;
        });
    }
}

bool ServiceIndex::load(storage::Store& store, const std::string& ns, const std::string& name) {
    const std::string scope = ns.empty() ? "" : ns + "/";
    const std::string prefix = "/registry/services/" + scope;
    // A request for service-1 can also mean a second port group of service.
    const bool slices = view_ == ServiceView::EndpointSlices;
    if (!store.visit(slices || ns.empty() ? prefix : prefix + name, [&](const std::string& key, const std::string& json) {
            if (!name.empty()) {
                const std::string_view service = std::string_view(key).substr(key.rfind('/') + 1);
                if (service != name && !(slices && name.size() > service.size() && name[service.size()] == '-' &&
                                         name.compare(0, service.size(), service) == 0)) return true;
            }
            add_service(json);
            return true;
        }).ok()) return false;
    return load_backends(store, scope, !slices && !services.empty());
}

bool ServiceIndex::load_for_ingress(storage::Store& store, const std::set<std::string>& keys) {
    if (!keys.empty() && !store.visit("/registry/services/", [&](const std::string& key, const std::string& json) {
            if (keys.count(key)) add_service(json);
            return true;
        }).ok()) return false;
    // Event streams can use an OnDemand Device without any Service.
    return load_backends(store, {}, true);
}

bool ServiceIndex::load_backends(storage::Store& store, const std::string& scope, bool devices) {
    if (devices && !store.visit("/registry/devices/" + scope, [&](const std::string&, const std::string& json) {
            add_device(json);
            return true;
        }).ok()) return false;
    if (services.empty()) return true;
    if (!store.visit("/registry/nodes/", [&](const std::string&, const std::string& json) {
            add_node(json);
            return true;
        }).ok()) return false;
    // Store::visit is in key order, already sorted by name within a namespace.
    return store.visit("/registry/pods/" + scope, [&](const std::string&, const std::string& json) {
        add_pod(json);
        return true;
    }).ok();
}

} // namespace kube32::models
