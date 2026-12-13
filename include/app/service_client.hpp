#pragma once

// Calls from pods: the host side of k32_http_call (see
// include/runtime/k32_app_abi.h), to Services in the cluster and to hosts
// outside it.
//
// The URL's host resolves as a Kubernetes DNS name does in a pod: <service>
// and <service>.<namespace>.svc[.cluster.local] name a Service.
// <hostname>.<service>.<namespace>.svc[.cluster.local] selects only
// the named endpoint of a headless Service.
// <service>.<namespace> names that Service when it exists and a host on the
// network otherwise (the search path ends with the name itself); an IPv4
// address and any other name are hosts outside the cluster. An https:// URL
// cannot address a cluster suffix. Pods serve plain HTTP.
//
// The Service is resolved to its ready pods as the ingress resolves its
// backends (the Service's selector, the target port by number or container
// port name). A pod on this node is called in-process on the caller's thread
// (AppPodHost::call_nested); any other pod through its node's pod HTTP server
// at the pod's IP and target port, over HTTP/1.1 with a small pool of
// keep-alive connections. Each call carries the chain of pods already serving
// the request (X-Kube32-Call-Chain), and a call that would re-enter one of
// them fails with K32_ERR_LOOP instead of waiting on itself.
//
// A Service that selects the driver pods of OnDemand Devices (Endpoints
// annotation kube32.io/on-demand-devices, models/device.hpp) reports each
// call as a use of those Devices (DeviceDemand). With no ready driver, the
// call waits for one (ServiceClientOptions::activation_wait_ms at most, and
// never past the call's own timeout), then goes on; a driver that does not
// start in time answers 503 {"device":...,"ok":false,"error":...}. A caller
// on this node's shared interpreter stack does not wait for a driver that
// starts on this node: that driver loads once the call returns.
//
// A host outside the cluster uses a pooled connection keyed by scheme,
// host and port. Each request checks the caller's current NetworkPolicy
// against the connected peer, including when the socket is reused. The
// lookup, the connect and every read end at the call's deadline and when
// the calling pod is being stopped.
//
// https:// URLs. A node with a TLS client (ServiceClientOptions::tls, the
// control plane) makes the connection itself, on one of a few TLS session
// threads started as they are first needed: the handshake runs on a stack of
// known size instead of the caller's (the shared interpreter stack), and the
// number of sessions bounds the memory they take. The caller's thread waits
// for its session; with every session in use the call fails at once with
// K32_ERR_BUSY. A node without one (a worker) forwards the call to the
// control plane's egress gateway (app/egress_gateway.hpp), which checks the
// calling pod's NetworkPolicies, connects and streams the answer back.
//
// With an EgressPolicySource every connection is checked against the
// NetworkPolicies that restrict the calling pod (app/egress_policy.hpp); a
// call none of them allows fails with K32_ERR_PERM. Name lookups are not
// subject to policy.

#include "app/egress_policy.hpp"
#include "app/ingress_routes.hpp"
#include "models/device.hpp"
#include "runtime/app_pod.hpp"
#include "osal/mutex.hpp"
#include "osal/socket.hpp"
#include "net/tls_peer.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kube32::storage { class Store; }
namespace kube32::osal { class TlsClient; }

namespace kube32::app {

// What a Service resolves to
struct ServiceTarget {
    std::vector<IngressEndpoint> endpoints;          // its ready pods
    std::string why;                                 // no endpoint: why
    bool no_service{false};                          // there is no such Service
    std::vector<models::OnDemandDevice> devices;     // OnDemand Devices whose driver pods it selects
};

class ServiceResolver {
public:
    virtual ~ServiceResolver() = default;
    // Service `ns/name` for its port `port` (0: the first port). True when
    // it has a ready pod. `fresh`: read again, not what an earlier call kept.
    virtual bool resolve(const std::string& ns, const std::string& name, uint16_t port, ServiceTarget& out, bool fresh = false) = 0;
};

// Reports uses of OnDemand Devices (docs/devices.md#activation) with
// `activate`: the activate subresource from a worker, the Device controller
// itself on the control plane. While a Device's driver answers, at most once
// per idleSeconds/4 for each Device; while callers wait for it to start, at
// most once a second; after a report that failed, again a second later.
class DeviceDemand {
public:
    using Activate = std::function<bool(const std::string& ns, const std::string& name, std::string_view caller)>;
    explicit DeviceDemand(Activate activate = nullptr) : activate_(std::move(activate)) {}
    bool enabled() const { return static_cast<bool>(activate_); }
    // Callers in namespace `ns` use `devices`; `running`: their drivers answer
    void use(const std::string& ns, const std::vector<models::OnDemandDevice>& devices, bool running,
             std::string_view caller = {});

private:
    Activate activate_;
    osal::Mutex mutex_;
    std::map<std::string, uint64_t> next_;   // "<namespace>/<name>" -> earliest time of the next report
};

// From the object store on the control plane. A change to a Service,
// Pod, Device or Node listener invalidates the cached result.
std::unique_ptr<ServiceResolver> make_store_service_resolver(storage::Store& store);
// From the API server (workers): the Service and its Endpoints, kept for
// `ttl_ms`. `api_get(path, body)` returns the HTTP status.
std::unique_ptr<ServiceResolver> make_api_service_resolver(std::function<int(const std::string&, std::string&)> api_get,
                                                           uint32_t ttl_ms = 3000);

struct ServiceClientOptions {
    size_t pool_size{2};          // idle keep-alive connections kept, all targets together
    uint32_t connect_timeout_ms{2000};
    // Looks up a host outside the cluster: 0 with its IPv4 address (host
    // byte order), or an errno. Unset: osal::Socket::resolve_ipv4.
    std::function<int(const std::string& host, uint32_t timeout_ms, uint32_t& out)> resolve_host;
    // The largest response head (status line and headers) a host outside the
    // cluster may send; a larger one fails the call with K32_ERR_IO
    size_t response_head_bytes{1024};
    // https:// URLs made on this node: the trust settings (kept by the
    // caller), how many sessions may be open at once, and the stack of the
    // threads that run them
    osal::TlsClient* tls{nullptr};
    size_t tls_sessions{2};
    size_t tls_stack_bytes{16384};
    bool tls_stack_in_psram{false};
    // https:// URLs forwarded (without `tls`): the control plane's API server
    // and the bearer token it expects (empty: none). Neither: K32_ERR_NOTSUP.
    std::string gateway_host;
    uint16_t gateway_port{6443};
    std::string gateway_token;
    net::TlsPeer::Ptr gateway_tls;
    // OnDemand Devices (DeviceDemand): how a use is reported (unset: never),
    // this node's name, and how long a call waits for an Idle Device's driver
    DeviceDemand::Activate activate_device;
    std::string node_name;
    uint32_t activation_wait_ms{10000};
};

struct ResponseBody;   // where an answer goes as it is read (service_client.cpp)

// Work for a TLS session thread; `release` frees its session for the next
// call before the job returns
using TlsJob = std::function<void(const std::function<void()>& release)>;
class TlsSessions;

class ServiceClient {
public:
    explicit ServiceClient(std::unique_ptr<ServiceResolver> resolver, ServiceClientOptions opts = {},
                           std::unique_ptr<EgressPolicySource> egress = nullptr);
    ~ServiceClient();

    // One k32_http_call. Returns the HTTP status or a negative K32_ERR_*.
    int32_t call(const runtime::ServiceCallRequest& req, runtime::BufferResponseSink& sink);

    // The egress gateway's side of a forwarded https call. Runs `job` on a
    // free TLS session thread; false when every session is in use (or this
    // node makes no TLS connections). The job calls the `release` it is
    // given once the host's connection is closed, before the caller hears
    // the end of the answer.
    bool start_tls_session(TlsJob job);
    // An https call of pod req.caller_pod, on the current thread (a TLS
    // session): its NetworkPolicies, the connection, the answer to `sink` as
    // it arrives; reading ends once more than `limit` body bytes came.
    int32_t call_https_here(const runtime::ServiceCallRequest& req, runtime::AppResponseSink& sink, size_t limit);
    bool makes_tls() const { return opts_.tls != nullptr; }
    // The control plane's API server moved: https calls forwarded from now
    // on go to host:port. A call in flight finishes where it began.
    void set_gateway(const std::string& host, uint16_t port);

    struct Stats {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> local{0};
        std::atomic<uint64_t> remote{0};
        std::atomic<uint64_t> external{0};   // calls to hosts outside the cluster
        std::atomic<uint64_t> https{0};      // TLS connections made here
        std::atomic<uint64_t> forwarded{0};  // https calls sent to the egress gateway
        std::atomic<uint64_t> busy{0};       // https calls refused: every TLS session in use
        std::atomic<uint64_t> denied{0};     // by NetworkPolicy
        std::atomic<uint64_t> failed{0};
        std::atomic<uint64_t> reused{0};     // remote calls on a pooled connection
        std::atomic<uint64_t> activated{0};  // calls that waited for an OnDemand Device's driver to start
    };
    const Stats& stats() const { return stats_; }

    // A k32_http_call URL taken apart (see the resolution rules above)
    struct Target {
        bool https{false};
        std::string host;             // as written
        uint16_t port{0};             // 0: not given
        std::string path;             // "/...", with the query
        std::string service, ns;      // a Service the host may name (ns empty: the caller's)
        std::string hostname;         // a named endpoint of a headless Service
        bool external{false};         // a host outside the cluster
        bool or_external{false};      // <service>.<namespace>: outside the cluster when there is no such Service
        uint32_t ip{0};               // the host as an IPv4 address (host byte order), else 0
    };
    static bool parse_target(std::string_view url, Target& out);

private:
    // The Service selects an OnDemand Device whose driver does not run: waits
    // for an endpoint. 0 once `target` has one, else the answer the caller got.
    int32_t await_driver(const runtime::ServiceCallRequest& req, const Target& t, const std::string& ns, ServiceTarget& target,
                         ResponseBody& out);
    int32_t call_service(const runtime::ServiceCallRequest& req, const Target& t, const std::string& ns,
                         std::vector<IngressEndpoint>& eps, ResponseBody& out);
    int32_t call_https(const runtime::ServiceCallRequest& req, const Target& t, ResponseBody& out);
    int32_t call_external(const runtime::ServiceCallRequest& req, const Target& t, ResponseBody& out);
    int32_t call_gateway(const runtime::ServiceCallRequest& req, const Target& t, ResponseBody& out);
    int32_t call_remote(const runtime::ServiceCallRequest& req, const IngressEndpoint& ep, const std::string& host,
                        const std::string& path, ResponseBody& out);
    // The caller's NetworkPolicy scope; false: denied before any connection
    bool egress_scope(const runtime::ServiceCallRequest& req, EgressScope& out, const std::string& target);
    void log_denied(std::string_view caller, const std::string& target, const std::string& why);
    void log_tls(std::string_view caller, const std::string& target, const std::string& what);
    osal::Socket take_idle(const std::string& key, uint16_t port, bool& reused, uint32_t* peer = nullptr);
    void put_idle(osal::Socket sock, const std::string& key, uint16_t port, uint32_t peer = 0);

    std::unique_ptr<ServiceResolver> resolver_;
    ServiceClientOptions opts_;
    // opts_.gateway_host and gateway_port change in set_gateway: read through gateway()
    mutable osal::Mutex gateway_mutex_;
    std::string gateway(uint16_t& port) const;
    std::unique_ptr<EgressPolicySource> egress_;
    DeviceDemand demand_;
    Stats stats_;
    std::atomic<uint32_t> rr_{0};
    std::atomic<uint64_t> last_denial_log_ms_{0};
    std::atomic<uint64_t> last_tls_log_ms_{0};
    std::atomic<uint32_t> sessions_logged_{0};

    struct Idle {
        osal::Socket sock;
        std::string key;
        uint16_t port{0};
        uint32_t peer{0};   // connected IPv4 address of an external host
    };
    osal::Mutex pool_mutex_;
    std::vector<Idle> idle_;
    osal::Mutex sessions_mutex_;
    std::unique_ptr<TlsSessions> sessions_;
};

// Makes `client` the k32_http_call implementation (nullptr removes it).
void install_service_client(ServiceClient* client);

} // namespace kube32::app
