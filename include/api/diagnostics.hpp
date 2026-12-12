#pragma once

#include "api/http_types.hpp"
#include "storage/store.hpp"

#include <array>
#include <atomic>

namespace kube32::api {

struct HttpServerMetrics;

enum class ReadyCheck : size_t {
    Ping, Storage, Startup, Housekeeping, Watches, Scheduler, NodeLifecycle,
    Deployments, Workloads, Devices, Checkpoints, Kubelet, PodServer, Ingress, Count
};

// The application enables only the services it runs. Scraping a board
// never traverses its objects or holds a reference to a controller thread.
class Diagnostics {
public:
    void check(ReadyCheck component, bool ok);
    void tick(uint64_t now_ms, uint64_t deployments, uint64_t workloads, uint64_t devices, uint64_t checkpoints);
    void set_http_metrics(const HttpServerMetrics* metrics) { http_ = metrics; }

    HttpResponse probe(const HttpRequest& req, storage::JournalState journal, uint64_t now_ms) const;
    HttpResponse metrics(const HttpRequest& req, const storage::Store& store, size_t streams, uint64_t now_ms) const;

private:
    static constexpr size_t kCount = static_cast<size_t>(ReadyCheck::Count);
    enum State : uint8_t { Disabled, Healthy, Failed };
    using Snapshot = std::array<State, kCount>;
    Snapshot snapshot(storage::JournalState journal, uint64_t now_ms) const;
    std::atomic<State> checks_[kCount]{};
    std::atomic<uint64_t> last_tick_ms_{0};
    std::atomic<uint64_t> passes_[4]{};
    const HttpServerMetrics* http_{nullptr};
};

} // namespace kube32::api
