#include "api/diagnostics.hpp"
#include "api/http_server.hpp"
#include "api/selectors.hpp"
#include "osal/system.hpp"
#include "runtime/pod_log.hpp"

#include <algorithm>
#include <cstdio>

namespace kube32::api {
namespace {

constexpr const char* kNames[] = {
    "ping", "storage", "startup", "housekeeping", "watches", "scheduler", "node-lifecycle",
    "deployments", "workloads", "devices", "checkpoints", "kubelet", "pod-server", "ingress"
};

constexpr size_t index(ReadyCheck c) { return static_cast<size_t>(c); }
static_assert(std::size(kNames) == index(ReadyCheck::Count));

bool reading(const HttpRequest& req) {
    return req.method == HttpMethod::Get || req.method == HttpMethod::Head;
}

// Fixed-point seconds also work with small embedded printf builds and
// locales where the decimal separator is a comma.
std::string seconds(uint64_t us) {
    char fraction[10];
    std::snprintf(fraction, sizeof(fraction), ".%06u", static_cast<unsigned>(us % 1000000));
    return std::to_string(us / 1000000) + fraction;
}

} // namespace

void Diagnostics::check(ReadyCheck component, bool ok) {
    checks_[index(component)].store(ok ? Healthy : Failed);
}

void Diagnostics::tick(uint64_t now_ms, uint64_t deployments, uint64_t workloads, uint64_t devices, uint64_t checkpoints) {
    passes_[0].store(deployments);
    passes_[1].store(workloads);
    passes_[2].store(devices);
    passes_[3].store(checkpoints);
    last_tick_ms_.store(now_ms);
    check(ReadyCheck::Housekeeping, true);
}

Diagnostics::Snapshot Diagnostics::snapshot(storage::JournalState journal, uint64_t now_ms) const {
    Snapshot state;
    for (size_t i = 0; i < kCount; ++i) state[i] = checks_[i].load();
    state[index(ReadyCheck::Ping)] = Healthy;
    state[index(ReadyCheck::Storage)] =
        journal == storage::JournalState::Unrecovered || journal == storage::JournalState::WriteFailed ? Failed : Healthy;
    // The housekeeping loop normally ticks once a second. Allow slow
    // flash reclamation and a tick concurrent with this request.
    const uint64_t last = last_tick_ms_.load();
    if (state[index(ReadyCheck::Housekeeping)] != Disabled && now_ms > last && now_ms - last > 30000)
        state[index(ReadyCheck::Housekeeping)] = Failed;
    return state;
}

HttpResponse Diagnostics::probe(const HttpRequest& req, storage::JournalState journal, uint64_t now_ms) const {
    if (!reading(req)) return RouteHandler::make_status(405, "MethodNotAllowed", "Use GET or HEAD for probes");
    const std::string_view path(req.path);
    const size_t slash = path.find('/', 1);
    const auto probe = path.substr(1, slash == path.npos ? path.npos : slash - 1);
    const auto only = slash == path.npos ? std::string_view{} : path.substr(slash + 1);
    const auto state = snapshot(journal, now_ms);
    std::string value;
    const bool verbose = req.method != HttpMethod::Head && query_param(req.query_string, "verbose", value);
    HttpResponse resp;
    resp.content_type = "text/plain";
    bool matched = false, ok = true;
    for (size_t i = 0; i < kCount; ++i) {
        if (probe == "livez" && i != index(ReadyCheck::Ping)) continue;
        if (state[i] == Disabled || (!only.empty() && only != kNames[i])) continue;
        matched = true;
        const bool healthy = state[i] == Healthy;
        ok = ok && healthy;
        if (verbose) {
            resp.body += healthy ? "[+]" : "[-]";
            resp.body += kNames[i];
            resp.body += healthy ? " ok\n" : " failed\n";
        }
    }
    resp.status_code = !matched ? 404 : ok ? 200 : 503;
    if (req.method != HttpMethod::Head) {
        if (!matched) resp.body = "unknown check";
        else if (!verbose) resp.body = ok ? "ok" : "failed";
        else {
            resp.body.append(probe);
            resp.body += ok ? " check passed\n" : " check failed\n";
        }
    }
    return resp;
}

HttpResponse Diagnostics::metrics(const HttpRequest& req, const storage::Store& store, size_t streams, uint64_t now_ms) const {
    if (!reading(req)) return RouteHandler::make_status(405, "MethodNotAllowed", "Use GET or HEAD for metrics");
    HttpResponse resp;
    resp.status_code = 200;
    resp.content_type = "text/plain; version=0.0.4; charset=utf-8";
    if (req.method == HttpMethod::Head) return resp;
    auto& out = resp.body;
    out.reserve(3584);
    auto metric = [&](const char* name, uint64_t value, bool counter = false) {
        out += "# TYPE kube32_";
        out += name;
        out += counter ? " counter\nkube32_" : " gauge\nkube32_";
        out += name;
        out += ' ';
        out += std::to_string(value);
        out += '\n';
    };
    const auto state = snapshot(store.journal_state(), now_ms);
    metric("ready", std::find(state.begin(), state.end(), Failed) == state.end());
    out += "# TYPE kube32_ready_check gauge\n";
    for (size_t i = 0; i < kCount; ++i) {
        if (state[i] == Disabled) continue;
        out += "kube32_ready_check{check=\"";
        out += kNames[i];
        out += state[i] == Healthy ? "\"} 1\n" : "\"} 0\n";
    }
    metric("uptime_seconds", now_ms / 1000);
    metric("heap_free_bytes", osal::System::get_free_heap_bytes());
    metric("psram_free_bytes", osal::System::get_free_psram_bytes());
    metric("watch_streams", streams);
    const auto logs = runtime::PodLogStore::apiserver().persistence_stats();
    metric("log_queue_bytes", logs.queued_bytes);
    metric("log_queue_operations", logs.queued_operations);
    metric("log_dropped_bytes_total", logs.dropped_bytes, true);
    metric("log_storage_errors_total", logs.errors, true);
    if (http_) {
        metric("api_requests_total", http_->requests.load(), true);
        metric("api_transport_errors_total", http_->errors.load(), true);
        metric("api_connections_total", http_->connections.load(), true);
        metric("api_active_connections", http_->active.load());
        uint32_t p50, p99;
        http_->percentiles(p50, p99);
        out += "# TYPE kube32_api_request_duration_seconds summary\n";
        out += "kube32_api_request_duration_seconds{quantile=\"0.5\"} " + seconds(p50) + "\n";
        out += "kube32_api_request_duration_seconds{quantile=\"0.99\"} " + seconds(p99) + "\n";
        out += "kube32_api_request_duration_seconds_sum " + seconds(http_->total_us.load()) + "\n";
        out += "kube32_api_request_duration_seconds_count " + std::to_string(http_->requests.load()) + "\n";
    }
    if (state[index(ReadyCheck::Housekeeping)] != Disabled) {
        out += "# TYPE kube32_controller_passes_total counter\n";
        for (size_t i = 0; i < std::size(passes_); ++i) {
            out += "kube32_controller_passes_total{controller=\"";
            out += kNames[index(ReadyCheck::Deployments) + i];
            out += "\"} " + std::to_string(passes_[i].load()) + "\n";
        }
    }
    metric("store_revision", store.current_version());
    storage::PersistenceStats journal;
    const bool enabled = store.persistence_stats(journal);
    metric("journal_enabled", enabled);
    if (enabled) {
        metric("journal_capacity_bytes", journal.capacity_bytes);
        metric("journal_live_bytes", journal.live_bytes);
        metric("journal_live_keys", journal.live_keys);
        metric("journal_pending_keys", journal.pending_keys);
        metric("journal_bytes_written_total", journal.bytes_written, true);
        metric("journal_sectors_erased_total", journal.sectors_erased, true);
        metric("journal_write_errors_total", journal.write_errors, true);
    }
    return resp;
}

} // namespace kube32::api
