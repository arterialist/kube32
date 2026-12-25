#include "app/ingress_controller.hpp"
#include "backend_watch.hpp"
#include "app/pod_server.hpp"
#include "embedded/embedded_blobs.hpp"
#include "ipc/channel.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <unordered_map>

namespace kube32::app {

// =============================================================================
// SseHub
// =============================================================================
SseHub::SseHub() = default;
SseHub::~SseHub() { stop(); }

bool SseHub::start() {
    if (running_.load()) return true;
    running_.store(true);
    thread_ = std::make_unique<osal::Thread>();
    osal::Thread::Config cfg;
    cfg.name = "k32_sse";
    cfg.stack_size = 4096;
    cfg.priority = 6;
#if defined(ESP_PLATFORM)
    cfg.core_affinity = 0;
#endif
    bool ok = thread_->start([](void* p) { static_cast<SseHub*>(p)->run(); }, this, cfg);
    if (!ok) running_.store(false);
    return ok;
}

void SseHub::stop() {
    if (running_.load()) {
        {
            osal::LockGuard queue(queue_mutex_);
            running_.store(false);
            wake_ = true;
            queue_cv_.notify_all();
        }
        if (thread_) { thread_->join(); thread_.reset(); }
    }
    {
        osal::LockGuard guard(mutex_);
        for (auto& c : clients_) c.sock.close();
        clients_.clear();
        client_count_.store(0);
    }
    osal::LockGuard queue(queue_mutex_);
    pending_.clear();
}

void SseHub::add(osal::Socket sock, Subscription sub) {
    {
        osal::LockGuard guard(mutex_);
        if (clients_.size() >= max_clients_ && !clients_.empty()) {
            // Drop the oldest viewer so the newest tab always gets a stream
            clients_.front().sock.close();
            clients_.erase(clients_.begin());
        }
        sock.set_nonblocking(true);
        sock.set_tcp_nodelay(true);
        Client c;
        c.sock = std::move(sock);
        c.sub = std::move(sub);
        clients_.push_back(std::move(c));
        client_count_.store(clients_.size(), std::memory_order_release);
        presence_dirty_ = true;
    }
    osal::LockGuard queue(queue_mutex_);
    wake_ = true;
    queue_cv_.notify_one();
}

void SseHub::broadcast(uint32_t topic_hash, std::string_view event, std::string_view data) {
    if (client_count_.load(std::memory_order_acquire) == 0) return;
    Frame f;
    f.topic_hash = topic_hash;
    f.text.reserve(event.size() + data.size() + 16);
    if (!event.empty()) f.text.append("event: ").append(event.data(), event.size()).append("\n");
    f.text.append("data: ").append(data.data(), data.size()).append("\n\n");
    osal::LockGuard guard(queue_mutex_);
    events_received_.fetch_add(1, std::memory_order_relaxed);
    if (pending_.size() < kMaxPending) pending_.push_back(std::move(f));
    else events_dropped_.fetch_add(1, std::memory_order_relaxed);
    wake_ = true;
    queue_cv_.notify_one();
}

void SseHub::retain_streams(const std::vector<uint32_t>& stream_ids) {
    bool changed = false;
    {
        osal::LockGuard guard(mutex_);
        for (size_t i = 0; i < clients_.size();) {
            if (std::find(stream_ids.begin(), stream_ids.end(), clients_[i].sub.stream_id) == stream_ids.end()) {
                clients_[i].sock.close();
                clients_.erase(clients_.begin() + static_cast<long>(i));
                changed = true;
            } else {
                ++i;
            }
        }
        if (changed) {
            client_count_.store(clients_.size(), std::memory_order_release);
            presence_dirty_ = true;
        }
    }
    if (changed) {
        osal::LockGuard queue(queue_mutex_);
        wake_ = true;
        queue_cv_.notify_one();
    }
}

size_t SseHub::count() const {
    return client_count_.load(std::memory_order_acquire);
}

size_t SseHub::count_streams(const std::vector<uint32_t>& stream_ids) const {
    osal::LockGuard guard(mutex_);
    size_t n = 0;
    for (const auto& c : clients_) {
        if (std::find(stream_ids.begin(), stream_ids.end(), c.sub.stream_id) != stream_ids.end()) n++;
    }
    return n;
}

bool SseHub::has_listeners(uint32_t topic_hash) const {
    osal::LockGuard guard(mutex_);
    for (const auto& c : clients_) {
        if (std::find(c.sub.topics.begin(), c.sub.topics.end(), topic_hash) != c.sub.topics.end()) return true;
    }
    return false;
}

void SseHub::queue_to(Client& c, const char* data, size_t len) {
    if (c.dead) return;
    if (c.out.size() - c.sent + len > kMaxBacklog) {
        // Too far behind: the connection closes and its viewer reconnects
        c.dead = true;
        events_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (c.sent >= 4096) {
        c.out.erase(0, c.sent);
        c.sent = 0;
    }
    c.out.append(data, len);
}

bool SseHub::flush(Client& c, uint64_t now_ms) {
    while (!c.dead && c.sent < c.out.size()) {
        const ssize_t n = c.sock.send(c.out.data() + c.sent, c.out.size() - c.sent);
        if (n > 0) {
            c.sent += static_cast<size_t>(n);
            c.stalled_since = 0;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            // The socket's buffer is full: the rest goes on a later pass
            if (c.stalled_since == 0) c.stalled_since = now_ms;
            else if (now_ms - c.stalled_since >= kStallMs) c.dead = true;
            return !c.dead;
        }
        c.dead = true;   // the viewer went away
    }
    if (c.out.capacity() > 4096) std::string().swap(c.out);   // a backlog's memory goes back
    else c.out.clear();
    c.sent = 0;
    return false;
}

bool SseHub::remove_dead() {
    bool removed = false;
    for (size_t i = 0; i < clients_.size();) {
        if (clients_[i].dead) {
            clients_[i].sock.close();
            clients_.erase(clients_.begin() + static_cast<long>(i));
            removed = true;
        } else {
            ++i;
        }
    }
    if (removed) {
        client_count_.store(clients_.size(), std::memory_order_release);
    }
    return removed;
}

void SseHub::send_to(uint32_t topic_hash, const std::string& frame) {
    for (auto& c : clients_) {
        if (topic_hash == 0 || std::find(c.sub.topics.begin(), c.sub.topics.end(), topic_hash) != c.sub.topics.end()) {
            queue_to(c, frame.data(), frame.size());
        }
    }
}

void SseHub::send_presence() {
    // One "presence" event per stream whose viewer count changed
    std::map<uint32_t, size_t> counts;
    for (const auto& c : clients_) counts[c.sub.stream_id]++;
    for (auto it = presence_sent_.begin(); it != presence_sent_.end();) {
        if (counts.find(it->first) == counts.end()) it = presence_sent_.erase(it); else ++it;
    }
    for (const auto& kv : counts) {
        size_t& last = presence_sent_[kv.first];
        if (last == kv.second) continue;
        last = kv.second;
        char buf[64];
        int l = snprintf(buf, sizeof(buf), "event: presence\ndata: {\"viewers\":%zu}\n\n", kv.second);
        for (auto& c : clients_) {
            if (c.sub.stream_id == kv.first && c.sub.presence) queue_to(c, buf, static_cast<size_t>(l));
        }
    }
}

void SseHub::run() {
    uint64_t last_ping = 0;
    std::vector<Frame> batch;
    while (running_.load()) {
        bool backlog = false;
        size_t taken = 0;
        try {
            batch.clear();
            {
                osal::LockGuard guard(queue_mutex_);
                batch.swap(pending_);
                wake_ = false;
            }
            taken = batch.size();
            uint64_t now = osal::System::get_uptime_ms();
            osal::LockGuard guard(mutex_);
            for (const auto& f : batch) {
                send_to(f.topic_hash, f.text);
                events_sent_.fetch_add(1, std::memory_order_relaxed);
            }
            taken = 0;
            if (now - last_ping >= 15000) {
                last_ping = now;
                static const std::string ping = ": ping\n\n";
                send_to(0, ping);
            }
            if (presence_dirty_) {
                presence_dirty_ = false;
                send_presence();
            }
            for (auto& c : clients_) backlog |= flush(c, now);
            if (remove_dead()) {
                send_presence();
                for (auto& c : clients_) backlog |= flush(c, now);
                if (remove_dead()) presence_dirty_ = true;
            }
        } catch (const std::exception&) {
            // out of memory: what this pass took is lost, the next one starts soon
            events_dropped_.fetch_add(taken, std::memory_order_relaxed);
        }
        osal::System::feed_watchdog();
        // Wake immediately when broadcast()/add() queues work; retry backlog quickly
        osal::UniqueLock<osal::Mutex> qlock(queue_mutex_);
        if (running_.load() && pending_.empty() && !wake_) {
            queue_cv_.wait_for(qlock, backlog ? 10 : 250, [this] { return !running_.load() || !pending_.empty() || wake_; });
        }
    }
}

// =============================================================================
// IngressController
// =============================================================================
static uint32_t topic_hash(const std::string& topic) { return ipc::fnv1a_32(topic); }

// SSE event name of a channel message: its "type" (or "t") field, else none
static std::string_view event_name(std::string_view payload) {
    size_t klen = 8;
    size_t pos = payload.find("\"type\":\"");
    if (pos == std::string_view::npos) { pos = payload.find("\"t\":\""); klen = 5; }
    if (pos == std::string_view::npos) return {};
    size_t start = pos + klen;
    size_t end = payload.find('"', start);
    if (end == std::string_view::npos || end - start > 32) return {};
    return payload.substr(start, end - start);
}

static std::string_view request_path(const api::HttpRequest& req) {
    std::string_view raw = req.raw_uri;
    if (raw.empty() || raw.front() != '/') return req.path;
    size_t q = raw.find('?');
    return q == std::string_view::npos ? raw : raw.substr(0, q);
}

// The namespace of the Ingress a route comes from
static std::string route_namespace(const RouteTable& table, const IngressRoute& route) {
    if (route.ingress >= table.ingresses.size()) return "default";
    const std::string& key = table.ingresses[route.ingress].key;
    return key.substr(0, key.find('/'));
}

IngressController::IngressController(IngressControllerOptions opts)
    : opts_(std::move(opts)), demand_(opts_.activate_device), hub_(std::make_shared<SseHub>()),
      changes_(std::make_unique<BackendWatch>()) {
    hub_->set_max_clients(opts_.max_stream_clients);
}

IngressController::~IngressController() {
    stop();
}

bool IngressController::start() {
    if (opts_.store) changes_->start(*opts_.store, true);

    api::HttpServerOptions o;
    o.host = "0.0.0.0";
    o.port = opts_.port;
    o.backlog = 8;
    o.rx_buffer_size = opts_.rx_buffer;
    o.max_body_size = 16 * 1024;
    o.workers = opts_.workers;
    o.worker_stack_bytes = opts_.worker_stack;
    o.worker_core_affinity = opts_.core_affinity;
    o.worker_priority = opts_.worker_priority;
    o.acceptor_priority = opts_.acceptor_priority;
    o.worker_stack_in_psram = opts_.stacks_in_psram;
    o.keepalive_timeout_ms = 8000;
    o.accept_queue_depth = 8;
    o.name = "k32_ing";
    server_ = std::make_unique<api::HttpServer>(o, static_cast<storage::Store*>(nullptr), nullptr);
    server_->set_handler(this);
    if (!server_->start()) {
        std::printf("[INGRESS] failed to bind port %u\n", static_cast<unsigned>(opts_.port));
        return false;
    }
    hub_->start();
    std::printf("[INGRESS] controller on :%u (%u workers), routes from networking.k8s.io/v1 Ingress\n",
                static_cast<unsigned>(opts_.port), static_cast<unsigned>(o.workers));
    return true;
}

void IngressController::stop() {
    changes_->stop();
    {
        osal::LockGuard guard(build_mutex_);
        for (const auto& kv : topic_subs_) ipc::ChannelManager::instance().unsubscribe(kv.second);
        topic_subs_.clear();
    }
    hub_->stop();
    if (server_) server_->stop();
    osal::LockGuard guard(pool_mutex_);
    for (auto& u : pool_) u->sock.close();
    pool_.clear();
}

// ---------------------------------------------------------------------------
// Routing table
// ---------------------------------------------------------------------------
std::shared_ptr<const RouteTable> IngressController::routes() {
    osal::LockGuard guard(table_mutex_);
    return table_;
}

void IngressController::refresh_routes() {
    osal::LockGuard guard(build_mutex_);
    rebuild_locked();
}

std::shared_ptr<const RouteTable> IngressController::current_routes() {
    if (built_revision_.load() == changes_->revision()) return routes();
    // Never dispatch a new request on the previous table after readiness
    // has changed. Other workers wait only for this in-memory rebuild.
    osal::LockGuard guard(build_mutex_);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (built_revision_.load() == changes_->revision()) return routes();
        rebuild_locked();
    }
    return built_revision_.load() == changes_->revision() ? routes() : nullptr;
}

void IngressController::rebuild_locked() {
    if (!opts_.store) return;
    const auto revision = changes_->revision();
    std::shared_ptr<RouteTable> table;
    try {
        std::shared_ptr<const RouteTable> previous = routes();
        table = build_route_table(*opts_.store, previous.get());
        if (!table) return;
    } catch (const std::exception& e) {
        // Leave the revision pending. The next request or tick retries.
        std::printf("[INGRESS] routing table rebuild skipped: %s\n", e.what());
        return;
    }
    sync_subscriptions_locked(*table);
    std::vector<uint32_t> streams;
    for (const auto& r : table->routes) {
        if (r.kind == BackendKind::EventStream) streams.push_back(r.stream_id);
    }
    hub_->retain_streams(streams);
    {
        osal::LockGuard guard(table_mutex_);
        table_ = table;
    }
    built_revision_.store(revision);
}

void IngressController::sync_subscriptions_locked(const RouteTable& table) {
    for (auto it = topic_subs_.begin(); it != topic_subs_.end();) {
        if (std::find(table.channel_topics.begin(), table.channel_topics.end(), it->first) == table.channel_topics.end()) {
            ipc::ChannelManager::instance().unsubscribe(it->second);
            it = topic_subs_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& topic : table.channel_topics) {
        if (topic_subs_.count(topic)) continue;
        std::shared_ptr<SseHub> hub = hub_;
        uint32_t hash = topic_hash(topic);
        topic_subs_[topic] = ipc::ChannelManager::instance().subscribe(topic, [hub, hash](std::string_view, uint32_t, const uint8_t* data, size_t len) {
            std::string_view payload(reinterpret_cast<const char*>(data), len);
            hub->broadcast(hash, event_name(payload), payload);
        });
    }
}

// Records the controller's address in status.loadBalancer of every served
// Ingress (kubectl's ADDRESS column). Skips the write when it is current.
void IngressController::sync_status() {
    if (!opts_.store || !opts_.address) return;
    std::string addr = opts_.address();
    std::shared_ptr<const RouteTable> t = routes();
    if (addr.empty() || !t) return;
    for (const auto& info : t->ingresses) {
        if (info.address_ip == addr) continue;
        size_t slash = info.key.find('/');
        std::string key = "/registry/ingresses/" + info.key.substr(0, slash) + "/" + info.key.substr(slash + 1);
        std::string json;
        uint64_t version = 0;
        if (!opts_.store->get_extended(key, json, &version).ok()) continue;
        models::JsonValue doc;
        std::string err;
        if (!models::parse_json(json, doc, err) || !doc.is_object()) continue;
        models::JsonValue ip_entry(models::JsonType::Object);
        ip_entry.set("ip", models::jstr(addr));
        models::JsonValue list(models::JsonType::Array);
        list.mutable_items().push_back(std::move(ip_entry));
        models::JsonValue lb(models::JsonType::Object);
        lb.set("ingress", std::move(list));
        models::JsonValue status(models::JsonType::Object);
        status.set("loadBalancer", std::move(lb));
        doc.set("status", std::move(status));
        // A concurrent update wins; the next tick retries. Written to the
        // journal like any change: a write kept off flash would leave the
        // Ingress itself out of it, and a restart would lose the object.
        opts_.store->put_extended(key, doc.to_string(), true, true, version, nullptr);
    }
}

void IngressController::tick() {
    if (!opts_.store) return;
    if (built_revision_.load() != changes_->revision()) refresh_routes();
    sync_status();
    std::shared_ptr<const RouteTable> t = routes();
    if (!t) return;

    // kube32.io/stats-topic: one line per Ingress per tick
    for (size_t i = 0; i < t->ingresses.size(); ++i) {
        const IngressInfo& info = t->ingresses[i];
        uint64_t total = info.counters->requests.load();
        uint64_t delta = total - info.counters->requests_at_last_tick;
        info.counters->requests_at_last_tick = total;
        if (info.stats_topic.empty()) continue;
        std::vector<uint32_t> streams;
        for (const auto& r : t->routes) {
            if (r.kind == BackendKind::EventStream && r.ingress == i) streams.push_back(r.stream_id);
        }
        char line[160];
        int l = snprintf(line, sizeof(line), "{\"t\":\"stats\",\"ingress\":\"%s\",\"rps\":%llu,\"viewers\":%zu}",
                         info.key.c_str(), static_cast<unsigned long long>(delta), hub_->count_streams(streams));
        if (l > 0 && static_cast<size_t>(l) < sizeof(line)) {
            ipc::ChannelManager::instance().publish("kube32/ingress", info.stats_topic, reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(l));
        }
    }

    // Streams of OnDemand Devices' topics: in use while a client listens
    if (demand_.enabled()) {
        for (const auto& r : t->routes) {
            if (r.kind == BackendKind::EventStream && !r.devices.empty() && hub_->count_streams({r.stream_id}) > 0) {
                demand_.use(route_namespace(*t, r), r.devices, true);
            }
        }
    }

    // kube32.cluster streams: telemetry every 2 s while someone listens
    uint64_t now = osal::System::get_uptime_ms();
    static const uint32_t kClusterHash = topic_hash(kTopicClusterTelemetry);
    if (now - last_telemetry_ms_ >= 2000 && hub_->has_listeners(kClusterHash)) {
        last_telemetry_ms_ = now;
        // Telemetry is best effort: an allocation failure skips one update
        // instead of aborting the node
        try {
            hub_->broadcast(kClusterHash, "cluster", build_cluster_json());
        } catch (const std::exception& e) {
            std::printf("[INGRESS] telemetry skipped: %s\n", e.what());
        }
    }
}

// ---------------------------------------------------------------------------
// Request dispatch
// ---------------------------------------------------------------------------
bool IngressController::handle(api::HttpConnection& conn) {
    const api::HttpRequest& req = conn.request();
    std::string_view path = request_path(req);
    std::shared_ptr<const RouteTable> table = current_routes();
    if (!table) {
        return conn.send_simple(503, "application/json", R"({"error":"unavailable","message":"routes are refreshing"})",
                                "Retry-After: 1\r\n");
    }
    const IngressRoute* route = table->match(req.host, path);
    if (!route) {
        stats_.not_found.fetch_add(1, std::memory_order_relaxed);
        return conn.send_simple(404, "application/json", "{\"error\":\"not_found\",\"message\":\"no Ingress rule matches this host and path\"}");
    }
    table->ingresses[route->ingress].counters->requests.fetch_add(1, std::memory_order_relaxed);
    switch (route->kind) {
        case BackendKind::Service:
            if (!route->devices.empty() && demand_.enabled()) {
                const bool running = !route->endpoints.empty();
                demand_.use(route_namespace(*table, *route), route->devices, running);
                if (!running && !await_driver(req, path, table, route)) {
                    stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
                    std::string names;
                    for (const auto& d : route->devices) names += (names.empty() ? "" : ", ") + d.name;
                    return conn.send_simple(503, "application/json",
                                            "{\"error\":\"unavailable\",\"message\":\"the driver of Device " + names + " did not start within " +
                                                std::to_string(opts_.activation_wait_ms) + " ms\"}",
                                            "Retry-After: 2\r\n");
                }
            }
            return serve_service(conn, *route);
        case BackendKind::StaticBundle:
            return serve_bundle(conn, *route, path);
        case BackendKind::EventStream:
            return serve_stream(conn, *route);
        case BackendKind::Telemetry:
            if (req.method != api::HttpMethod::Get && req.method != api::HttpMethod::Head) {
                return conn.send_simple(405, "application/json", "{\"error\":\"method_not_allowed\"}");
            }
            return conn.send_simple(200, "application/json", build_cluster_json(), "Cache-Control: no-store\r\n");
    }
    return conn.send_simple(500, "application/json", "{\"error\":\"internal\"}");
}

bool IngressController::serve_bundle(api::HttpConnection& conn, const IngressRoute& route, std::string_view path) {
    const api::HttpRequest& req = conn.request();
    if (req.method != api::HttpMethod::Get && req.method != api::HttpMethod::Head) {
        return conn.send_simple(405, "application/json", "{\"error\":\"method_not_allowed\"}");
    }
    std::string file = bundle_relative_path(route, path);
    if (file.back() == '/') file += "index.html";
    size_t count = 0;
    const embedded::EmbeddedAsset* assets = embedded::assets(count);
    const embedded::EmbeddedAsset* match = nullptr;
    const embedded::EmbeddedAsset* index = nullptr;
    // A file stored both plain and gzip-compressed: the variant the client takes
    auto better = [&](const embedded::EmbeddedAsset* have, const embedded::EmbeddedAsset* cand) {
        return !have || (cand->gzip == req.accepts_gzip && have->gzip != req.accepts_gzip);
    };
    for (size_t i = 0; i < count; ++i) {
        if (route.bundle != assets[i].bundle) continue;
        if (file == assets[i].path) { if (better(match, &assets[i])) match = &assets[i]; continue; }
        if (std::strcmp(assets[i].path, "/index.html") == 0 && better(index, &assets[i])) index = &assets[i];
    }
    if (!match) {
        // Single-page app fallback: client-side routes have no file extension
        std::string_view last = std::string_view(file).substr(file.rfind('/') + 1);
        if (last.find('.') == std::string_view::npos) match = index;
    }
    if (!match) {
        return conn.send_simple(404, "application/json", "{\"error\":\"not_found\",\"message\":\"no such file in bundle " + route.bundle + "\"}");
    }
    stats_.static_hits.fetch_add(1, std::memory_order_relaxed);
    if (match->gzip && !req.accepts_gzip) {
        // Files are stored compressed and cannot be inflated here; browsers
        // accept gzip, curl needs --compressed
        return conn.send_simple(406, "text/plain", "file is stored gzip-compressed; send Accept-Encoding: gzip\n");
    }
    char etag[24];
    snprintf(etag, sizeof(etag), "%zx-%x", match->len, static_cast<unsigned>(reinterpret_cast<uintptr_t>(match->data) & 0xffff));
    // index.html is revalidated on every load; other files are cached for an
    // hour (bundle file names carry no content hash)
    const char* cache = (std::strcmp(match->path, "/index.html") == 0) ? "no-cache" : "public, max-age=3600";
    return conn.send_blob(match->content_type, match->data, match->len, match->gzip, etag, cache);
}

bool IngressController::await_driver(const api::HttpRequest& req, std::string_view path, std::shared_ptr<const RouteTable>& table,
                                     const IngressRoute*& route) {
    const uint64_t start = osal::System::get_uptime_ms();
    const std::string ns = route_namespace(*table, *route);
    while (osal::System::get_uptime_ms() - start < opts_.activation_wait_ms) {
        osal::Thread::sleep_ms(100);
        std::shared_ptr<const RouteTable> now = current_routes();
        const IngressRoute* r = now ? now->match(req.host, path) : nullptr;
        if (!r || r->kind != BackendKind::Service) return false;
        if (!r->endpoints.empty()) {
            table = std::move(now);
            route = r;
            return true;
        }
        demand_.use(ns, r->devices, false);
    }
    return false;
}

bool IngressController::serve_stream(api::HttpConnection& conn, const IngressRoute& route) {
    const api::HttpRequest& req = conn.request();
    if (req.method != api::HttpMethod::Get) return conn.send_simple(405, "text/plain", "GET only\n");
    // Readings flow once the Devices' drivers run
    if (!route.devices.empty()) {
        std::shared_ptr<const RouteTable> t = routes();
        if (t) demand_.use(route_namespace(*t, route), route.devices, false);
    }
    SseHub::Subscription sub;
    sub.stream_id = route.stream_id;
    for (const auto& t : route.topics) {
        if (t == kTopicPresence) sub.presence = true;
        else sub.topics.push_back(topic_hash(t));
    }
    // Head for an unbounded stream: no framing, connection stays open
    const char* head =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "X-Accel-Buffering: no\r\n"
        "\r\n"
        "retry: 2000\n\n";
    if (!conn.send_raw(head, std::strlen(head))) return true;
    hub_->add(conn.take_socket(), std::move(sub));
    return true;
}

bool IngressController::serve_service(api::HttpConnection& conn, const IngressRoute& route) {
    if (route.endpoints.empty()) {
        stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
        std::string body = "{\"error\":\"unavailable\",\"message\":\"" + route.unavailable + "\"}";
        return conn.send_simple(503, "application/json", body, "Retry-After: 2\r\n");
    }
    // A pod on this node is called directly; otherwise round robin over the others
    const IngressEndpoint* ep = nullptr;
    for (const auto& e : route.endpoints) {
        if (runtime::AppPodHost::instance().pod_handles_requests(e.pod)) { ep = &e; break; }
    }
    if (!ep) {
        const IngressEndpoint& remote = route.endpoints[rr_.fetch_add(1, std::memory_order_relaxed) % route.endpoints.size()];
        if (remote.ip.empty()) {
            stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
            return conn.send_simple(503, "application/json", "{\"error\":\"unavailable\",\"message\":\"pod " + remote.pod + " has no IP yet\"}", "Retry-After: 2\r\n");
        }
        return proxy_upstream(conn, remote);
    }

    stats_.local_calls.fetch_add(1, std::memory_order_relaxed);
    runtime::AppRequest areq = app_request_from(conn.request());
    HttpAppSink sink(conn);
    uint64_t t_call = osal::Thread::get_time_us();
    int32_t rc = runtime::AppPodHost::instance().handle(ep->pod, areq, sink);
    {
        // Where a large response spends its time: inside the guest or in
        // socket writes made on its behalf. Bounded diagnostic.
        static int logged = 0;
        uint32_t total_us = static_cast<uint32_t>(osal::Thread::get_time_us() - t_call);
        if (sink.bytes() >= 16384 && logged < 20) {
            logged++;
            printf("[INGRESS] %.*s: %u bytes in %u ms, %u ms of it in %u socket writes\n",
                   (int)areq.path_and_query.size(), areq.path_and_query.data(), (unsigned)sink.bytes(),
                   (unsigned)(total_us / 1000), (unsigned)(sink.socket_us() / 1000), (unsigned)sink.flushes());
        }
    }
    if (rc < 0 && !conn.responded()) {
        return conn.send_simple(502, "application/json", "{\"error\":\"pod_failure\"}");
    }
    return true;
}

// ---------------------------------------------------------------------------
// Proxy to a pod HTTP server on another node
// ---------------------------------------------------------------------------
IngressController::Upstream* IngressController::acquire_upstream(const std::string& ip, uint16_t port) {
    osal::LockGuard guard(pool_mutex_);
    for (auto& u : pool_) {
        if (!u->in_use && u->ip == ip && u->port == port) {
            u->in_use = true;
            return u.get();
        }
    }
    if (pool_.size() < opts_.upstream_pool_size) {
        auto u = std::make_unique<Upstream>();
        u->ip = ip;
        u->port = port;
        u->in_use = true;
        pool_.push_back(std::move(u));
        return pool_.back().get();
    }
    // Full: reuse an idle slot that belongs to another target
    for (auto& u : pool_) {
        if (!u->in_use) {
            u->sock.close();
            u->ip = ip;
            u->port = port;
            u->in_use = true;
            return u.get();
        }
    }
    return nullptr;
}

void IngressController::release_upstream(Upstream* u, bool reusable) {
    osal::LockGuard guard(pool_mutex_);
    if (!reusable) u->sock.close();
    u->in_use = false;
}

// Finds "\r\n\r\n" in a buffer starting from `from`; returns offset of body or npos
static size_t find_head_end(const char* buf, size_t len, size_t from = 0) {
    size_t start = from > 3 ? from : 3;
    for (size_t i = start; i < len; ++i) {
        if (buf[i - 3] == '\r' && buf[i - 2] == '\n' && buf[i - 1] == '\r' && buf[i] == '\n') return i + 1;
    }
    return std::string::npos;
}

// Streaming chunked transfer framing scanner for zero-copy passthrough.
// Tracks exact chunk boundaries (size line + optional extension + payload +
// CRLF + optional trailers + final CRLF) without buffering payload bytes.
struct ChunkPassthrough {
    enum class State { SizeLine, SizeBws, SizeExt, SizeLF, Data, DataCR, DataLF, TrailerLineStart, TrailerLine, TrailerLineLF, FinalLF, Done, Bad };
    State state{State::SizeLine};
    size_t chunk_size{0};
    bool has_digit{false};
    size_t remaining{0};

    size_t scan(const char* data, size_t len) {
        size_t i = 0;
        while (i < len && state != State::Done && state != State::Bad) {
            switch (state) {
                case State::SizeLine: {
                    const char c = data[i++];
                    if (c == '\r') {
                        if (!has_digit) { state = State::Bad; break; }
                        state = State::SizeLF;
                    } else if (c == ';') {
                        if (!has_digit) { state = State::Bad; break; }
                        state = State::SizeExt;
                    } else if (c == ' ' || c == '\t') {
                        // RFC 9112 §7.1.1: no leading whitespace before chunk-size;
                        // trailing BWS is only allowed before ';' or CRLF.
                        if (!has_digit) { state = State::Bad; break; }
                        state = State::SizeBws;
                    } else {
                        unsigned d = 0;
                        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
                        else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
                        else { state = State::Bad; break; }
                        if (chunk_size > (SIZE_MAX >> 4)) { state = State::Bad; break; }
                        chunk_size = (chunk_size << 4) | d;
                        has_digit = true;
                    }
                    break;
                }
                case State::SizeBws: {
                    const char c = data[i++];
                    if (c == ' ' || c == '\t') {
                        break;
                    } else if (c == ';') {
                        state = State::SizeExt;
                    } else if (c == '\r') {
                        state = State::SizeLF;
                    } else {
                        state = State::Bad;
                    }
                    break;
                }
                case State::SizeExt: {
                    const char c = data[i++];
                    if (c == '\r') state = State::SizeLF;
                    else if (c == '\n') state = State::Bad;
                    break;
                }
                case State::SizeLF:
                    if (data[i++] != '\n') { state = State::Bad; break; }
                    if (chunk_size == 0) {
                        state = State::TrailerLineStart;
                    } else {
                        remaining = chunk_size;
                        state = State::Data;
                    }
                    chunk_size = 0;
                    has_digit = false;
                    break;
                case State::Data: {
                    const size_t skip = std::min(remaining, len - i);
                    i += skip;
                    remaining -= skip;
                    if (remaining == 0) state = State::DataCR;
                    break;
                }
                case State::DataCR:
                    if (data[i++] != '\r') { state = State::Bad; break; }
                    state = State::DataLF;
                    break;
                case State::DataLF:
                    if (data[i++] != '\n') { state = State::Bad; break; }
                    state = State::SizeLine;
                    break;
                case State::TrailerLineStart:
                    if (data[i++] == '\r') state = State::FinalLF;
                    else state = State::TrailerLine;
                    break;
                case State::TrailerLine:
                    if (data[i++] == '\r') state = State::TrailerLineLF;
                    break;
                case State::TrailerLineLF:
                    if (data[i++] != '\n') { state = State::Bad; break; }
                    state = State::TrailerLineStart;
                    break;
                case State::FinalLF:
                    if (data[i++] != '\n') { state = State::Bad; break; }
                    state = State::Done;
                    break;
                default:
                    break;
            }
        }
        return i;
    }
};

bool IngressController::proxy_upstream(api::HttpConnection& conn, const IngressEndpoint& ep) {
    const api::HttpRequest& req = conn.request();
    char* buf = conn.scratch();
    const size_t cap = conn.scratch_capacity();
    const std::string& ip = ep.ip;
    const uint16_t port = ep.port;

    for (int attempt = 0; attempt < 2; ++attempt) {
        Upstream* up = acquire_upstream(ip, port);
        if (!up) {
            return conn.send_simple(503, "application/json", "{\"error\":\"busy\",\"message\":\"upstream pool exhausted\"}", "Retry-After: 1\r\n");
        }
        bool fresh = false;
        if (!up->sock.is_valid()) {
            up->sock = osal::Socket();
            if (!up->sock.create(osal::SocketType::Tcp) || !up->sock.connect(ip.c_str(), port, opts_.upstream_timeout_ms)) {
                release_upstream(up, false);
                stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
                return conn.send_simple(502, "application/json", "{\"error\":\"bad_gateway\",\"message\":\"cannot reach the pod's node\"}");
            }
            up->sock.set_tcp_nodelay(true);
            fresh = true;
            if (attempt > 0) stats_.upstream_reconnects.fetch_add(1, std::memory_order_relaxed);
        }
        up->sock.set_timeout(opts_.upstream_timeout_ms, opts_.upstream_timeout_ms);

        // ---- Send request --------------------------------------------------
        int n = snprintf(buf, cap,
                         "%s %s HTTP/1.1\r\n"
                         "Host: %s\r\n"
                         "X-Kube32-Pod: %s\r\n"
                         "X-Forwarded-For: %s\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: keep-alive\r\n",
                         api::http_method_str(req.method), req.raw_uri.c_str(), ip.c_str(),
                         ep.pod.c_str(), req.client_ip.c_str(), req.body.size());
        if (n <= 0 || static_cast<size_t>(n) >= cap - 512) {
            release_upstream(up, true);
            return conn.send_simple(414, "application/json", "{\"error\":\"uri_too_long\"}");
        }
        size_t off = static_cast<size_t>(n);
        auto add_header = [&](const char* name, std::string_view value) {
            if (value.empty()) return;
            const size_t nlen = std::strlen(name);
            if (off + nlen + 2 + value.size() + 2 < cap) {
                std::memcpy(buf + off, name, nlen);
                off += nlen;
                buf[off++] = ':';
                buf[off++] = ' ';
                std::memcpy(buf + off, value.data(), value.size());
                off += value.size();
                buf[off++] = '\r';
                buf[off++] = '\n';
            }
        };
        add_header("Cookie", req.cookie);
        add_header("Content-Type", req.content_type);
        add_header("X-Request-Id", req.request_id);
        if (req.accepts_gzip) add_header("Accept-Encoding", "gzip");
        if (off + 2 < cap) { buf[off++] = '\r'; buf[off++] = '\n'; }

        // Coalesce small request bodies into `buf` to send head+body in one TCP segment.
        bool body_coalesced = false;
        if (!req.body.empty() && req.body.size() <= 1024 && off + req.body.size() <= cap) {
            std::memcpy(buf + off, req.body.data(), req.body.size());
            off += req.body.size();
            body_coalesced = true;
        }
        bool sent = up->sock.send_all(buf, off) && (body_coalesced || req.body.empty() || up->sock.send_all(req.body.data(), req.body.size()));
        if (!sent) {
            release_upstream(up, false);
            if (!fresh && attempt == 0) continue; // stale keep-alive socket: reconnect once
            stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
            return conn.send_simple(502, "application/json", "{\"error\":\"bad_gateway\",\"message\":\"upstream write failed\"}");
        }

        // ---- Read response head ---------------------------------------------
        size_t have = 0;
        size_t head_end = std::string::npos;
        while (have < cap - 1) {
            ssize_t r = up->sock.recv(buf + have, cap - 1 - have);
            if (r <= 0) break;
            const size_t scan_from = have >= 3 ? have - 3 : 0;
            have += static_cast<size_t>(r);
            head_end = find_head_end(buf, have, scan_from);
            if (head_end != std::string::npos) break;
        }
        if (head_end == std::string::npos) {
            release_upstream(up, false);
            if (!fresh && attempt == 0 && have == 0) continue; // upstream closed idle keep-alive
            stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed);
            return conn.send_simple(504, "application/json", "{\"error\":\"gateway_timeout\",\"message\":\"pod did not answer in time\"}");
        }

        // ---- Parse what we need from the head ---------------------------------
        std::string_view head(buf, head_end);
        bool chunked = false;
        bool upstream_close = false;
        long content_length = -1;
        size_t line_start = head.find("\r\n");
        std::string_view status_line = head.substr(0, line_start == std::string_view::npos ? 0 : line_start);
        std::string rebuilt;
        rebuilt.reserve(head_end + 32);
        rebuilt.append(status_line.data(), status_line.size()).append("\r\n");
        size_t cur = (line_start == std::string_view::npos) ? head.size() : line_start + 2;
        while (cur < head.size()) {
            size_t eol = head.find("\r\n", cur);
            if (eol == std::string_view::npos || eol == cur) break;
            std::string_view line = head.substr(cur, eol - cur);
            cur = eol + 2;
            size_t colon = line.find(':');
            if (colon == std::string_view::npos) continue;
            std::string_view key = line.substr(0, colon);
            std::string_view val = line.substr(colon + 1);
            while (!val.empty() && val.front() == ' ') val.remove_prefix(1);
            if (key.size() == 10 && strncasecmp(key.data(), "Connection", 10) == 0) {
                if (val.size() >= 5 && strncasecmp(val.data(), "close", 5) == 0) upstream_close = true;
                continue; // rewritten below
            }
            if (key.size() == 17 && strncasecmp(key.data(), "Transfer-Encoding", 17) == 0 && val.find("chunked") != std::string_view::npos) chunked = true;
            if (key.size() == 14 && strncasecmp(key.data(), "Content-Length", 14) == 0) {
                long v = 0;
                const auto res = std::from_chars(val.data(), val.data() + val.size(), v);
                content_length = (res.ec == std::errc{}) ? v : 0;
            }
            rebuilt.append(line.data(), line.size()).append("\r\n");
        }
        rebuilt.append(conn.keep_alive() ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
        rebuilt.append("\r\n");
        if (!conn.send_raw(rebuilt.data(), rebuilt.size())) {
            release_upstream(up, false);
            return true;
        }

        // ---- Relay body -------------------------------------------------------
        size_t body_have = have - head_end;
        const char* body_ptr = buf + head_end;
        bool ok = true;
        if (chunked) {
            // Zero-copy streaming passthrough: track chunk framing directly over
            // each recv buffer without allocating or memmoving a pending string.
            ChunkPassthrough scanner;
            const char* ptr = body_ptr;
            size_t avail = body_have;
            while (ok && scanner.state != ChunkPassthrough::State::Done && scanner.state != ChunkPassthrough::State::Bad) {
                if (avail > 0) {
                    const size_t used = scanner.scan(ptr, avail);
                    if (scanner.state == ChunkPassthrough::State::Bad) {
                        ok = false;
                        break;
                    }
                    if (used > 0) {
                        ok = conn.send_raw(ptr, used);
                    }
                    if (scanner.state == ChunkPassthrough::State::Done) {
                        if (used < avail) upstream_close = true;
                        break;
                    }
                }
                if (!ok) break;
                ssize_t r = up->sock.recv(buf, cap);
                if (r <= 0) { ok = false; break; }
                ptr = buf;
                avail = static_cast<size_t>(r);
            }
            if (scanner.state != ChunkPassthrough::State::Done) ok = false;
        } else if (content_length >= 0) {
            size_t remaining = static_cast<size_t>(content_length);
            size_t take = std::min(remaining, body_have);
            if (take > 0) ok = conn.send_raw(body_ptr, take);
            remaining -= take;
            while (ok && remaining > 0) {
                ssize_t r = up->sock.recv(buf, std::min(remaining, cap));
                if (r <= 0) { ok = false; break; }
                ok = conn.send_raw(buf, static_cast<size_t>(r));
                remaining -= static_cast<size_t>(r);
            }
        } else {
            // Unknown length: relay until upstream closes
            if (body_have > 0) ok = conn.send_raw(body_ptr, body_have);
            while (ok) {
                ssize_t r = up->sock.recv(buf, cap);
                if (r <= 0) break;
                ok = conn.send_raw(buf, static_cast<size_t>(r));
            }
            upstream_close = true;
            conn.set_close();
        }
        stats_.proxied.fetch_add(1, std::memory_order_relaxed);
        if (!ok) { stats_.proxy_errors.fetch_add(1, std::memory_order_relaxed); conn.set_close(); }
        release_upstream(up, ok && !upstream_close);
        return true;
    }
    return conn.send_simple(502, "application/json", "{\"error\":\"bad_gateway\"}");
}

// ---------------------------------------------------------------------------
// Cluster telemetry
// ---------------------------------------------------------------------------
namespace {
inline void append_u64(std::string& out, uint64_t v) {
    char num[24];
    const auto res = std::to_chars(num, num + sizeof(num), v);
    out.append(num, static_cast<size_t>(res.ptr - num));
}
inline void append_i64(std::string& out, int64_t v) {
    char num[24];
    const auto res = std::to_chars(num, num + sizeof(num), v);
    out.append(num, static_cast<size_t>(res.ptr - num));
}
} // namespace

std::string IngressController::build_cluster_json() {
    std::string out;
    out.reserve(2048);
    out.append("{\"nodes\":[");
    if (opts_.store) {
        const uint64_t cur_ver = opts_.store->current_version();
        std::vector<CachedNodeEntry> nodes_snapshot;
        bool need_rebuild = false;
        {
            osal::LockGuard guard(cluster_cache_mutex_);
            if (has_cached_nodes_ && cached_store_version_ == cur_ver) {
                nodes_snapshot = cached_nodes_;
            } else {
                need_rebuild = true;
            }
        }
        if (need_rebuild) {
            std::vector<std::string> nodes;
            opts_.store->list("/registry/nodes/", nodes);
            // Index pods by node_name in O(pods) instead of scanning all pods per node.
            std::unordered_map<std::string, std::string> pods_by_node;
            {
                std::vector<std::string> pod_jsons;
                opts_.store->list("/registry/pods/", pod_jsons);
                pods_by_node.reserve(nodes.size() + 4);
                for (const auto& pj : pod_jsons) {
                    const models::KubePod p = models::parse_pod_manifest(pj);
                    std::string& pj_out = pods_by_node[p.node_name];
                    if (!pj_out.empty()) pj_out.push_back(',');
                    pj_out.append("{\"name\":\"").append(p.name)
                          .append("\",\"phase\":\"").append(p.status)
                          .append("\",\"restarts\":");
                    append_i64(pj_out, p.restart_count);
                    pj_out.push_back('}');
                }
            }
            nodes_snapshot.reserve(nodes.size());
            for (const auto& nj : nodes) {
                models::JsonValue doc;
                std::string err;
                if (!models::parse_json(nj, doc, err)) continue;
                const models::JsonValue* meta = doc.get("metadata");
                std::string name = meta ? meta->get_string("name", "") : "";
                const models::JsonValue* status = doc.get("status");
                bool ready = false;
                std::string cap_psram;
                if (status) {
                    const models::JsonValue* conds = status->get("conditions");
                    if (conds && conds->is_array()) {
                        for (const auto& c : conds->items()) {
                            if (c.get_string("type", "") == "Ready") ready = (c.get_string("status", "") == "True");
                        }
                    }
                    const models::JsonValue* capv = status->get("capacity");
                    if (capv) cap_psram = capv->get_string("esp32.io/psram", capv->get_string("esp.io/psram", ""));
                }
                const models::JsonValue* ann = meta ? meta->get("annotations") : nullptr;
                auto annotation = [&](const char* key) { return ann && ann->is_object() ? ann->get_string(key, "") : std::string(); };
                const std::string free_heap = annotation("kube32.io/heap-free");
                const std::string free_psram = annotation("kube32.io/psram-free");
                const std::string free_pods = annotation("kube32.io/memory-free");
                bool is_cp = false;
                if (meta) {
                    const models::JsonValue* labels = meta->get("labels");
                    if (labels && labels->get("node-role.kubernetes.io/control-plane")) is_cp = true;
                }
                CachedNodeEntry entry;
                entry.is_local = (name == opts_.local_node_name);
                entry.prefix.reserve(256);
                entry.prefix.append("{\"name\":\"").append(name)
                            .append("\",\"role\":\"").append(is_cp ? "control-plane" : "worker")
                            .append("\",\"ready\":").append(ready ? "true" : "false");
                if (!free_heap.empty()) {
                    entry.prefix.append(",\"free_heap\":");
                    append_u64(entry.prefix, models::parse_quantity(free_heap));
                }
                if (!free_psram.empty()) {
                    entry.prefix.append(",\"free_psram\":");
                    append_u64(entry.prefix, models::parse_quantity(free_psram));
                }
                entry.prefix.append(",\"total_psram\":");
                append_u64(entry.prefix, models::parse_quantity(cap_psram));
                if (!free_pods.empty()) {
                    entry.prefix.append(",\"free_pod_memory\":");
                    append_u64(entry.prefix, models::parse_quantity(free_pods));
                }
                auto pit = pods_by_node.find(name);
                if (pit != pods_by_node.end()) {
                    entry.pods_json = std::move(pit->second);
                }
                nodes_snapshot.push_back(std::move(entry));
            }
            osal::LockGuard guard(cluster_cache_mutex_);
            cached_store_version_ = cur_ver;
            cached_nodes_ = nodes_snapshot;
            has_cached_nodes_ = true;
        }
        bool first = true;
        for (const auto& entry : nodes_snapshot) {
            if (!first) out.push_back(',');
            first = false;
            out.append(entry.prefix);
            if (entry.is_local) {
                const size_t min_free = osal::System::get_min_free_heap_bytes();   // 0: not tracked (host)
                if (min_free > 0) {
                    out.append(",\"min_free_heap\":");
                    append_u64(out, min_free);
                }
                out.append(",\"uptime_ms\":");
                append_u64(out, osal::System::get_uptime_ms());
                out.append(",\"free_heap_live\":");
                append_u64(out, osal::System::get_free_heap_bytes());
            }
            out.append(",\"pods\":[").append(entry.pods_json).append("]}");
        }
    }
    out.append("],\"ingress\":{");
    if (server_) {
        auto& m = server_->metrics();
        uint32_t p50 = 0, p99 = 0;
        m.percentiles(p50, p99);
        uint64_t reqs = m.requests.load();
        out.append("\"requests\":"); append_u64(out, reqs);
        out.append(",\"errors\":"); append_u64(out, m.errors.load());
        out.append(",\"active\":"); append_u64(out, m.active.load());
        out.append(",\"p50_us\":"); append_u64(out, p50);
        out.append(",\"p99_us\":"); append_u64(out, p99);
        out.append(",\"avg_us\":"); append_u64(out, reqs ? m.total_us.load() / reqs : 0);
        out.append(",\"workers\":"); append_u64(out, server_->options().workers);
        out.append(",\"uptime_ms\":"); append_u64(out, osal::System::get_uptime_ms());
        out.push_back(',');
    }
    out.append("\"active_sse\":"); append_u64(out, hub_->count());
    out.append(",\"sse_events\":"); append_u64(out, hub_->events_sent());
    out.append(",\"sse_received\":"); append_u64(out, hub_->events_received());
    out.append(",\"sse_dropped\":"); append_u64(out, hub_->events_dropped());
    out.append(",\"proxied\":"); append_u64(out, stats_.proxied.load());
    out.append(",\"proxy_errors\":"); append_u64(out, stats_.proxy_errors.load());
    out.append(",\"local_calls\":"); append_u64(out, stats_.local_calls.load());
    out.append(",\"static_hits\":"); append_u64(out, stats_.static_hits.load());
    out.append(",\"not_found\":"); append_u64(out, stats_.not_found.load());
    out.append("},\"link\":{");
    auto& cs = ipc::ChannelManager::instance().stats();
    out.append("\"espnow_frames_rx\":"); append_u64(out, cs.frames_received.load());
    out.append(",\"espnow_frames_tx\":"); append_u64(out, cs.frames_sent.load());
    out.append(",\"delivered\":"); append_u64(out, cs.frames_delivered.load());
    out.append(",\"dispatch_dropped\":"); append_u64(out, cs.dispatch_dropped.load());
    out.append(",\"crc_errors\":"); append_u64(out, cs.crc_errors.load());
    out.append(",\"send_errors\":"); append_u64(out, cs.send_errors.load());
    out.append(",\"reassembled\":"); append_u64(out, cs.reassembled_msgs.load());
    out.append(",\"hello_rx\":"); append_u64(out, cs.hello_rx.load());
    out.append(",\"published\":"); append_u64(out, cs.msgs_published.load());
    out.append(",\"publish_errors\":"); append_u64(out, cs.publish_errors.load());
    out.append(",\"fanout_skipped\":"); append_u64(out, cs.fanout_skipped.load());
    out.append(",\"rx_messages\":"); append_u64(out, cs.rx_messages.load());
    out.append(",\"rx_incomplete\":"); append_u64(out, cs.rx_incomplete.load());
    out.append(",\"rx_nomem\":"); append_u64(out, cs.rx_nomem.load());
    out.append(",\"rx_queue_full\":"); append_u64(out, cs.rx_queue_full.load());
    out.append(",\"peers\":[");
    bool pf = true;
    for (const auto& p : ipc::ChannelManager::instance().peers()) {
        if (!pf) out.push_back(',');
        pf = false;
        char mac[24];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", p.mac_address[0], p.mac_address[1], p.mac_address[2],
                 p.mac_address[3], p.mac_address[4], p.mac_address[5]);
        out.append("{\"node\":\"").append(p.node_name)
           .append("\",\"id\":"); append_u64(out, p.node_id);
        out.append(",\"mac\":\"").append(mac)
           .append("\",\"last_seen_ms\":"); append_u64(out, p.last_seen_ms);
        out.append(",\"hellos\":"); append_u64(out, p.hello_count);
        out.push_back('}');
    }
    out.append("]},\"now\":"); append_u64(out, osal::System::get_uptime_ms());
    out.push_back('}');
    return out;
}

} // namespace kube32::app
