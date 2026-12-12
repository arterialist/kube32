#pragma once

#include "models/device.hpp"

#include <list>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace kube32::storage { class Store; }

namespace kube32::models {

// A Pod selected by one or more Services. The node's HTTP listener and
// the workload port seen by NetworkPolicy are distinct on the simulator.
struct EndpointPod {
    std::string ns, name, uid, ip, node;
    uint16_t node_port{0};
    bool ready{false};
    bool terminating{false};
    std::vector<std::pair<std::string, uint16_t>> named_ports;
    std::string hostname, subdomain;
};

struct ServicePort {
    std::string name;
    std::string protocol;
    uint16_t port{0};
    uint16_t target_number{0};
    std::string target_name;
    uint16_t target(const EndpointPod& pod) const;
};

struct ServiceInfo {
    std::string ns, name, uid, created;
    JsonValue labels;
    std::vector<std::pair<std::string, std::string>> selector;
    std::vector<ServicePort> ports;
    std::vector<const EndpointPod*> pods;
    bool headless{false};
    bool publishes_hostname(const EndpointPod& pod) const {
        return headless && !pod.hostname.empty() && pod.subdomain == name && pod.ns == ns;
    }
};

enum class ServiceView { Traffic, Endpoints, EndpointSlices };

// One lookup or route rebuild. Process each manifest while the store lends
// it to us. Keep each matching Pod once, with stable addresses for the
// Services that share it. Do not keep Pod labels or any raw manifests.
class ServiceIndex {
public:
    explicit ServiceIndex(ServiceView view = ServiceView::Traffic) : view_(view) {}
    ServiceIndex(const ServiceIndex&) = delete;
    ServiceIndex& operator=(const ServiceIndex&) = delete;

    bool load(storage::Store& store, const std::string& ns = {}, const std::string& name = {});
    bool load_for_ingress(storage::Store& store, const std::set<std::string>& services);
    // For callers with snapshots, supply Services and Nodes before Pods.
    void add_service(const std::string& json);
    void add_node(const std::string& json);
    void add_pod(const std::string& json);
    void add_device(const std::string& json);
    void sort_pods();

    std::vector<ServiceInfo> services;
    std::vector<OnDemandDriver> drivers;

private:
    bool load_backends(storage::Store& store, const std::string& scope, bool devices);
    ServiceView view_;
    std::map<std::string, uint16_t> node_ports_;
    std::list<EndpointPod> pods_;
};

} // namespace kube32::models
