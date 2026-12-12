#pragma once

#include "api/http_types.hpp"
#include "api/diagnostics.hpp"
#include "api/event_recorder.hpp"
#include "api/inline_images.hpp"
#include "api/metrics_registry.hpp"
#include "storage/store.hpp"
#include "mem/monotonic_arena.hpp"
#include "scheduler/scheduler.hpp"

#include <string_view>
#include <memory>
#include <functional>
#include <vector>
#include "models/kube_models.hpp"

namespace kube32::osal {
class Socket;
}

namespace kube32::api {

class WatchHub;

enum class RouteCategory {
    DiscoveryVersion,
    DiscoveryApi,
    DiscoveryApis,
    DiscoveryApiV1,
    DiscoveryApisAppsV1,
    DiscoveryApisEventsV1,
    DiscoveryOpenApiV3,
    NodesCollection,
    NodeItem,
    NodeStatus,
    PodsClusterCollection,
    PodsNsCollection,
    PodItem,
    PodStatus,
    DeploymentsNsCollection,
    DeploymentItem,
    DeploymentStatus,
    DeploymentScale,
    DiscoveryApisCoordinationV1,
    DiscoveryApisAuthorizationV1,
    DiscoveryApisBatchV1,
    SelfSubjectAccessReviews,
    SelfSubjectRulesReviews,
    NamespacesCollection,
    LeasesNsCollection,
    LeaseItem,
    ServicesNsCollection,
    ServiceItem,
    DaemonSetsNsCollection,
    DaemonSetItem,
    JobsNsCollection,
    JobItem,
    // Added for kubectl/k9s parity
    DiscoveryApisAppsGroup,
    DiscoveryApisEventsGroup,
    DiscoveryApisMetricsGroup,
    DiscoveryApisMetricsV1beta1,
    NamespaceItem,
    EventsCollection,        // core/v1 or events.k8s.io/v1 (see RouteMatch::api_group)
    EventItem,
    ConfigMapsCollection,
    ConfigMapItem,
    SecretsCollection,
    SecretItem,
    PodLog,
    PodEviction,
    DiscoveryApisPolicyGroup,
    DiscoveryApisPolicyV1,
    PodDisruptionBudgetsCollection,
    PodDisruptionBudgetItem,
    PodDisruptionBudgetStatus,
    MetricsNodes,
    MetricsNodeItem,
    MetricsPods,
    MetricsPodItem,
    DiscoveryApisNetworkingGroup,
    DiscoveryApisNetworkingV1,
    IngressesCollection,
    IngressItem,
    NetworkPoliciesCollection,
    NetworkPolicyItem,
    // Computed from Services and their pods on every read (read-only)
    EndpointsCollection,
    EndpointsItem,
    DiscoveryApisDiscoveryGroup,
    DiscoveryApisDiscoveryV1,
    EndpointSlicesCollection,
    EndpointSliceItem,
    // kube32.io/v1 FirmwareRollouts (the staged image itself is served by
    // api/firmware_api.hpp) and Devices
    DiscoveryApisKube32Group,
    DiscoveryApisKube32V1,
    FirmwareRolloutsCollection,
    FirmwareRolloutItem,
    DevicesCollection,
    DeviceItem,
    DeviceStatus,
    DeviceActivate,          // POST: a use of the Device (OnDemand activation)
    // kube32.io/v1 Checkpoints; their data is served by api/checkpoint_api.hpp
    CheckpointsCollection,
    CheckpointItem,
    CheckpointStatus,
    // /apis/kube32.io/v1/images/<sha256>: a module pods carried inline
    // (api/inline_images.hpp)
    WasmImage,
    // /healthz, /livez, /readyz
    Health,
    Prometheus,
    NotFound
};

struct RouteMatch {
    RouteCategory category{RouteCategory::NotFound};
    std::string_view namespace_name;
    std::string_view resource_name;
    std::string_view subresource;
    std::string_view api_group;   // "" for core, else e.g. "events.k8s.io"
};

// Static description of a stored resource kind used by the generic list,
// watch and CRUD paths.
struct ResourceInfo {
    const char* kind;
    const char* api_version;
    const char* list_kind;
    const char* plural;
    const char* root;        // store prefix, e.g. "/registry/pods/"
    bool namespaced;
};

class RouteHandler {
public:
    explicit RouteHandler(storage::Store& store, scheduler::Scheduler* scheduler = nullptr);
    ~RouteHandler() = default;

    void set_scheduler(scheduler::Scheduler* scheduler) { scheduler_ = scheduler; }
    // Bearer token every request must present (Authorization: Bearer <token>),
    // except /healthz, /livez, /readyz and /version. Empty: authentication off.
    // Set before the server starts serving.
    void set_bearer_token(std::string token) { bearer_token_ = std::move(token); }
    bool authentication_enabled() const { return !bearer_token_.empty(); }
    // The request carries the bearer token (always true with authentication off)
    bool authenticated(const HttpRequest& req) const;
    // Streams (?watch=true, pod log follow) are handed to this hub; without one
    // the endpoints answer 501.
    void set_watch_hub(WatchHub* hub) { watch_hub_ = hub; }
    WatchHub* watch_hub() const { return watch_hub_; }
    // POST .../devices/<name>/activate reports a use of the Device to this
    // function (the Device controller's, models/device.hpp). Without one the
    // subresource answers 503.
    using DeviceActivator = std::function<void(const std::string& ns, const std::string& name)>;
    void set_device_activator(DeviceActivator fn) { device_activator_ = std::move(fn); }
    EventRecorder& events() { return events_; }
    Diagnostics& diagnostics() { return diagnostics_; }
    MetricsRegistry& metrics() { return metrics_; }
    InlineImages& inline_images() { return *images_; }
    // The filter a request body passes through as the server reads it, so
    // the inline images of a Pod or workload never sit in the body whole;
    // nullptr for bodies taken as they are
    std::unique_ptr<InlineImageFilter> body_filter(const HttpRequest& req) const;

    // Resource description for a route category; false for discovery/subresources.
    static bool resource_info(RouteCategory category, ResourceInfo& out);

    // Fast route pattern matcher
    static RouteMatch match_route(std::string_view path);

    // Primary request handling entry point
    HttpResponse handle_request(const HttpRequest& req, mem::MonotonicArena& arena, osal::Socket* client_sock = nullptr);

    // Standard Kubernetes Status object helper
    static HttpResponse make_status(int status_code, 
                                    std::string_view reason, 
                                    std::string_view message, 
                                    std::string_view name = "", 
                                    std::string_view kind = "");

private:
    // Every handler reads and writes through this view of the store: under
    // ?dryRun=All its writes are validated and dropped (see route_handler.cpp).
    std::unique_ptr<storage::Store> dry_run_view_;
    storage::Store& store_;
    scheduler::Scheduler* scheduler_{nullptr};
    std::string bearer_token_;
    WatchHub* watch_hub_{nullptr};
    EventRecorder events_;
    MetricsRegistry metrics_;
    Diagnostics diagnostics_;
    std::unique_ptr<InlineImages> images_;
    DeviceActivator device_activator_;

    std::string openapi_v3_document(const std::string& path) const;
    bool strict_fields_ok(RouteCategory category, std::string_view api_group, const std::string& body, std::string& out_unknown) const;
    HttpResponse dispatch(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock);
    HttpResponse handle_endpoints(const HttpRequest& req, const RouteMatch& match);
    bool workload_template_ok(RouteCategory category, const std::string& body, std::string& out_why) const;
    void seed_namespaces();
    // Shared helpers
    std::string list_json(const ResourceInfo& info, const std::vector<std::string>& jsons) const;
    // The request's field and label selectors, then its page (limit, continue)
    bool filter_list(const HttpRequest& req, std::vector<std::string>& jsons, HttpResponse& err_out) const;
    // filter_list() over the objects under `prefix`, matched in place: only
    // the objects the selectors keep are copied into `jsons`
    bool select_list(const HttpRequest& req, const std::string& prefix, std::vector<std::string>& jsons, HttpResponse& err_out) const;
    bool page_list(const HttpRequest& req, std::vector<std::string>& jsons, HttpResponse& err_out) const;
    void stamp_new_object(models::JsonValue& doc, const std::string& ns, const ResourceInfo& info) const;
    HttpResponse handle_watch(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock);
    HttpResponse handle_generic(const HttpRequest& req, const RouteMatch& match, const ResourceInfo& info, osal::Socket* client_sock = nullptr);
    HttpResponse handle_events(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock = nullptr);
    HttpResponse handle_pod_log(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock);
    HttpResponse handle_pod_eviction(const HttpRequest& req, const RouteMatch& match);
    HttpResponse handle_device_activate(const HttpRequest& req, const RouteMatch& match);
    HttpResponse delete_pod(const std::string& ns, const std::string& name, const std::string& key, std::string existing_json,
                            uint64_t existing_version, uint64_t grace, const models::JsonValue* preconditions);
    HttpResponse handle_metrics(const HttpRequest& req, const RouteMatch& match);
    HttpResponse handle_image(const HttpRequest& req, const RouteMatch& match, osal::Socket* client_sock);

    // Endpoint dispatchers
    HttpResponse handle_discovery(const HttpRequest& req, RouteCategory category);
    HttpResponse handle_nodes(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock = nullptr);
    HttpResponse handle_pods(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock = nullptr);
    HttpResponse handle_deployments(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock = nullptr);
    HttpResponse handle_leases(const HttpRequest& req, const RouteMatch& match, mem::MonotonicArena& arena, osal::Socket* client_sock = nullptr);
};

} // namespace kube32::api
