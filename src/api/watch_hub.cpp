#include "api/watch_hub.hpp"
#include "models/kube_models.hpp"
#include "osal/system.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/select.h>
#include <sys/time.h>

namespace kube32::api {

WatchHub::WatchHub(storage::Store& store, WatchHubOptions options)
    : store_(store), options_(options) {
    if (options_.max_streams == 0) options_.max_streams = 1;
    if (options_.queue_depth == 0) options_.queue_depth = 1;
}

WatchHub::~WatchHub() {
    stop();
}

bool WatchHub::start() {
    if (running_.load()) return true;
    running_.store(true);
    wake_pending_.store(false, std::memory_order_relaxed);
    if (wake_sock_.create(osal::SocketType::Udp) && wake_sock_.bind("127.0.0.1", 0)) {
        const int wfd = wake_sock_.native_handle();
#if !defined(ESP_PLATFORM)
        if (wfd >= 0 && wfd < FD_SETSIZE) {
            wake_sock_.set_nonblocking(true);
            wake_port_ = wake_sock_.local_port();
        } else {
            wake_sock_.close();
            wake_port_ = 0;
        }
#else
        if (wfd >= 0) {
            wake_sock_.set_nonblocking(true);
            wake_port_ = wake_sock_.local_port();
        } else {
            wake_sock_.close();
            wake_port_ = 0;
        }
#endif
    } else {
        wake_sock_.close();
        wake_port_ = 0;
    }
    uint64_t start_version = 0;
    store_watch_id_ = store_.observe_revisions("/registry/", [this](const EventPtr& event) {
        on_store_event(event);
    }, start_version);
    {
        // History before this hub started (an earlier boot of a persistent
        // store included) cannot be replayed: such watches must relist
        osal::LockGuard guard(mutex_);
        oldest_evicted_version_ = std::max(oldest_evicted_version_, start_version);
        latest_version_ = std::max(latest_version_, start_version);
    }
    thread_ = std::make_unique<osal::Thread>();
    osal::Thread::Config cfg;
    cfg.name = options_.thread_name;
    cfg.stack_size = options_.stack_bytes;
    cfg.priority = 4;
    cfg.core_affinity = options_.core_affinity;
    cfg.stack_in_psram = options_.stack_in_psram;
    bool ok = thread_->start([](void* p) { static_cast<WatchHub*>(p)->run(); }, this, cfg);
    if (!ok) {
        running_.store(false);
        store_.unwatch(store_watch_id_);
        store_watch_id_ = 0;
        wake_port_ = 0;
        wake_sock_.close();
    }
    return ok;
}

void WatchHub::wake() noexcept {
    if (wake_port_ && !wake_pending_.exchange(true, std::memory_order_acq_rel)) {
        if (wake_sock_.sendto("w", 1, "127.0.0.1", wake_port_) <= 0) {
            wake_pending_.store(false, std::memory_order_release);
        }
    }
}

void WatchHub::stop() {
    if (!running_.load()) return;
    running_.store(false);
    if (store_watch_id_) {
        store_.unwatch(store_watch_id_);
        store_watch_id_ = 0;
    }
    wake();
    if (thread_) {
        thread_->join();
        thread_.reset();
    }
    wake_port_ = 0;
    wake_sock_.close();
    wake_pending_.store(false, std::memory_order_relaxed);
    std::vector<std::unique_ptr<Stream>> closing;
    {
        osal::LockGuard guard(mutex_);
        closing.swap(streams_);
        replay_.clear();
        replay_bytes_ = 0;
    }
    for (auto& s : closing) finish(*s);
}

bool WatchHub::has_capacity() const {
    osal::LockGuard guard(mutex_);
    return streams_.size() < options_.max_streams;
}

size_t WatchHub::active_streams() const {
    osal::LockGuard guard(mutex_);
    return streams_.size();
}

bool WatchHub::add_watch(osal::Socket sock, WatchSpec spec, StreamGrant grant) {
    auto s = std::make_unique<Stream>();
    s->grant = std::move(grant);
    s->sock = std::move(sock);
    s->is_log = false;
    s->watch = std::move(spec);
    uint64_t now = osal::System::get_uptime_ms();
    uint32_t timeout_s = s->watch.timeout_s ? s->watch.timeout_s : options_.default_timeout_s;
    s->deadline_ms = now + static_cast<uint64_t>(timeout_s) * 1000ULL;
    s->next_bookmark_ms = now + options_.bookmark_interval_ms;
    s->sock.set_timeout(50, options_.send_timeout_ms);
    {
        osal::LockGuard guard(mutex_);
        if (!running_.load() || streams_.size() >= options_.max_streams) {
            return false;
        }
        streams_.push_back(std::move(s));
    }
    wake();
    return true;
}

bool LogFollowSpec::append(const runtime::PodLogRecord& line, std::string& payload) {
    if (line.unix_ms ? line.unix_ms < since_ms : absolute_time) return true;
    const std::string text = runtime::format_log_line(line, timestamps);
    const size_t n = text.size() > remaining_bytes ? static_cast<size_t>(remaining_bytes) : text.size();
    payload.append(text.data(), n);
    remaining_bytes -= n;
    return remaining_bytes != 0;
}

bool WatchHub::add_log_follow(osal::Socket sock, LogFollowSpec spec, StreamGrant grant) {
    auto s = std::make_unique<Stream>();
    s->grant = std::move(grant);
    s->sock = std::move(sock);
    s->is_log = true;
    s->log = std::move(spec);
    s->primed = true;
    uint64_t now = osal::System::get_uptime_ms();
    uint32_t timeout_s = s->log.timeout_s ? s->log.timeout_s : options_.default_timeout_s;
    s->deadline_ms = now + static_cast<uint64_t>(timeout_s) * 1000ULL;
    s->watch.prefix = "/registry/pods/" + s->log.pod_key;
    s->sock.set_timeout(50, options_.send_timeout_ms);
    {
        osal::LockGuard guard(mutex_);
        if (!running_.load() || streams_.size() >= options_.max_streams) {
            return false;
        }
        streams_.push_back(std::move(s));
    }
    wake();
    return true;
}

std::string WatchHub::frame(const char* type, const std::string& object_json) {
    std::string out;
    out.reserve(object_json.size() + 24);
    out += "{\"type\":\"";
    out += type;
    out += "\",\"object\":";
    out += object_json;
    out += "}\n";
    return out;
}

std::string WatchHub::expired_status(uint64_t resource_version) {
    return "{\"kind\":\"Status\",\"apiVersion\":\"v1\",\"metadata\":{},\"status\":\"Failure\","
           "\"message\":\"too old resource version: " + std::to_string(resource_version) + "\","
           "\"reason\":\"Expired\",\"code\":410}";
}

// Called in revision order under the tree lock. No code holding mutex_
// may call back into the store or do socket I/O. Share the original
// event across the replay buffer and all live streams.
void WatchHub::on_store_event(const EventPtr& qe) noexcept {
    bool notify = false;
    {
        osal::LockGuard guard(mutex_);
        const auto& ev = *qe;
        latest_version_ = ev.resource_version;
        auto bytes = [](const auto& e) { return e->key.size() + e->json.size() + e->previous.size(); };
        bool ring_kept = false;
        if (options_.replay_ring > 0 && bytes(qe) <= options_.replay_ring_bytes) {
            try {
                replay_.push_back(qe);
                replay_bytes_ += bytes(qe);
                ring_kept = true;
            } catch (const std::bad_alloc&) {
            }
            while (!replay_.empty() && (replay_.size() > options_.replay_ring || replay_bytes_ > options_.replay_ring_bytes)) {
                oldest_evicted_version_ = replay_.front()->resource_version;
                replay_bytes_ -= bytes(replay_.front());
                replay_.pop_front();
            }
        }
        // A resourceVersion watch from before this event cannot be served from the ring
        if (!ring_kept) {
            oldest_evicted_version_ = ev.resource_version;
            replay_.clear();
            replay_bytes_ = 0;
        }
        for (auto& s : streams_) {
            if (s->is_log) {
                if (s->watch.prefix == ev.key) {
                    s->check_log_pod.store(true);
                    notify = true;
                }
                continue;
            }
            if (ev.key.compare(0, s->watch.prefix.size(), s->watch.prefix) != 0) continue;
            notify = true;
            if (s->queue.size() >= options_.queue_depth) {
                s->overflow_at = ev.resource_version;
                continue;
            }
            try {
                s->queue.push_back(qe);
            } catch (const std::bad_alloc&) {
                s->overflow_at = ev.resource_version;
            }
        }
    }
    if (notify) wake();
}

bool WatchHub::history(const std::string& prefix, uint64_t after, uint64_t through, std::vector<EventPtr>& out) const {
    osal::LockGuard guard(mutex_);
    if (!running_.load() || after < oldest_evicted_version_ || after > through) return false;
    for (const auto& e : replay_) {
        if (e->resource_version > after && e->resource_version <= through && e->key.rfind(prefix, 0) == 0)
            out.push_back(e);
    }
    return true;
}

bool WatchHub::send_frame(Stream& s, const std::string& payload) {
    if (!s.grant.valid()) return false;
    char head[16];
    const int n = snprintf(head, sizeof(head), "%zx\r\n", payload.size());
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(head)) return false;
    const size_t hl = static_cast<size_t>(n);
    if (hl + payload.size() + 2 <= 512) {
        char wire[512];
        std::memcpy(wire, head, hl);
        if (!payload.empty()) std::memcpy(wire + hl, payload.data(), payload.size());
        wire[hl + payload.size()] = '\r';
        wire[hl + payload.size() + 1] = '\n';
        if (!s.sock.send_all(wire, hl + payload.size() + 2)) return false;
    } else {
        if (!s.sock.send_all(head, hl)) return false;
        if (!payload.empty() && !s.sock.send_all(payload.data(), payload.size())) return false;
        if (!s.sock.send_all("\r\n", 2)) return false;
    }
    frames_sent_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// One chunk {"type":"<type>","object":<object>}\n, sent in pieces: the
// object is not copied for each stream
bool WatchHub::send_watch_event(Stream& s, const char* type, const std::string& object_json, uint64_t version) {
    if (!s.grant.valid()) return false;
    if (s.watch.wrap) return send_frame(s, frame(type, s.watch.wrap(object_json, version)));
    char head[64];
    const size_t type_len = std::strlen(type);
    const size_t payload = 20 + type_len + object_json.size() + 2;   // {"type":"","object": and }\n
    const int n = snprintf(head, sizeof(head), "%zx\r\n{\"type\":\"%s\",\"object\":", payload, type);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(head)) return false;
    if (!s.sock.send_all(head, static_cast<size_t>(n))) return false;
    if (!s.sock.send_all(object_json.data(), object_json.size())) return false;
    if (!s.sock.send_all("}\n\r\n", 4)) return false;
    frames_sent_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void WatchHub::finish(Stream& s) {
    s.sock.send_all("0\r\n\r\n", 5);
    s.sock.close();
}

// Initial events are a snapshot even when the client supplies a lower
// bound. Never hold either the store or hub lock while writing a frame.
bool WatchHub::prime(Stream& s) {
    if (!s.watch.since_version || s.watch.send_initial_events) {
        std::vector<storage::StoredValue> jsons;
        uint64_t snapshot = 0;
        const auto read = store_.visit_snapshot(s.watch.prefix, [&](const auto&, const auto& json) {
            if (json && s.watch.selector.matches_json(*json)) jsons.push_back(json);
            return true;
        }, snapshot);
        if (!read.ok() || s.watch.since_version > snapshot) {
            send_frame(s, frame("ERROR", expired_status(s.watch.since_version)));
            return false;
        }
        for (auto& json : jsons) {
            if (!send_watch_event(s, "ADDED", *json, snapshot)) return false;
            json.reset();
            osal::Thread::yield();
        }
        s.sent_version = snapshot;
        return !s.watch.send_initial_events || send_initial_events_end(s);
    }

    const auto current = store_.current_version();
    std::vector<EventPtr> history;
    uint64_t through = 0;
    bool expired = false;
    {
        osal::LockGuard guard(mutex_);
        through = std::max(current, latest_version_);
        expired = s.watch.since_version < oldest_evicted_version_ || s.watch.since_version > through;
        if (!expired) for (const auto& e : replay_) {
            if (e->resource_version > s.watch.since_version && e->key.rfind(s.watch.prefix, 0) == 0)
                history.push_back(e);
        }
    }
    if (expired) {
        send_frame(s, frame("ERROR", expired_status(s.watch.since_version)));
        return false;
    }
    s.sent_version = s.watch.since_version;
    if (!flush(s, history)) return false;
    s.sent_version = through;
    return true;
}

// WatchList (sendInitialEvents=true): client-go treats the stream as its LIST
// and waits for a BOOKMARK carrying the initial-events-end annotation before
// it considers the cache synced. k9s uses this for every view.
bool WatchHub::send_initial_events_end(Stream& s) {
    std::string obj = "{\"kind\":\"" + s.watch.kind + "\",\"apiVersion\":\"" + s.watch.api_version +
                      "\",\"metadata\":{\"resourceVersion\":\"" + std::to_string(s.sent_version) +
                      "\",\"annotations\":{\"k8s.io/initial-events-end\":\"true\"}}}";
    return send_frame(s, frame("BOOKMARK", obj));
}

bool WatchHub::flush(Stream& s, std::vector<EventPtr>& batch) {
    using storage::WatchEventType;
    for (const auto& e : batch) {
        // The pending queue can overlap the initial snapshot or replay.
        // Discard only events already covered by those exact revisions.
        const auto version = e->resource_version;
        if (version <= s.sent_version) continue;
        const bool removed = e->type == WatchEventType::Deleted;
        const bool now = !removed && s.watch.selector.matches_json(e->json);
        const auto& old = removed ? e->json : e->previous;
        const bool before = e->type != WatchEventType::Added && s.watch.selector.matches_json(old);
        if (now) {
            if (!send_watch_event(s, before ? "MODIFIED" : "ADDED", e->json, version)) return false;
        } else if (before) {
            // A selector stopped matching, or the object was deleted.
            // Send its last visible state stamped with the new revision.
            if (!send_watch_event(s, "DELETED", storage::inject_resource_version(old, version), version)) return false;
        }
        s.sent_version = version;
        osal::Thread::yield();
    }
    return true;
}

bool WatchHub::poll_log(Stream& s, uint64_t now_ms) {
    // The store hook wakes only this Pod's followers. Idle streams need
    // no Pod copies, JSON parsing or flash reads on the poll interval.
    bool gone = false;
    if (s.check_log_pod.exchange(false)) {
        std::string json, why;
        models::JsonValue pod;
        if (!store_.get(s.watch.prefix, json).ok()) {
            gone = true;
        } else {
            if (!models::parse_json(json, pod, why)) return false;
            const auto* meta = pod.get("metadata");
            const auto* status = pod.get("status");
            const auto phase = status ? status->get_string("phase") : "";
            const auto& uid = s.log.cursor.pod_uid;
            if (!uid.empty() && (!meta || meta->get_string("uid") != uid)) gone = true;
            // A worker can send its last log batch just after terminal status.
            if (!s.log_finish_ms && (phase == "Succeeded" || phase == "Failed")) s.log_finish_ms = now_ms + 1000;
        }
    }
    const bool closing = gone || (s.log_finish_ms && now_ms >= s.log_finish_ms);
    std::vector<runtime::PodLogRecord> recs;
    const auto state = runtime::PodLogStore::apiserver().follow(s.log.pod_key, s.log.cursor, closing ? 0 : 32, recs);
    std::string payload;
    for (const auto& r : recs) if (!s.log.append(r, payload)) break;
    if (!payload.empty() && !send_frame(s, payload)) return false;
    return !closing && state != runtime::LogRead::Ended && s.log.remaining_bytes != 0;
}

// One pass over one stream: false when it ends
bool WatchHub::serve(Stream& s, uint64_t now, std::vector<EventPtr>& pending, uint64_t overflow_at) {
    if (s.is_log) return poll_log(s, now);
    bool alive = true;
    if (!s.primed) {
        s.primed = true;
        alive = prime(s);
    }
    if (alive && overflow_at > s.sent_version) {
        send_frame(s, frame("ERROR", expired_status(s.watch.since_version)));
        alive = false;
    }
    if (alive && !pending.empty()) alive = flush(s, pending);
    if (alive) s.sent_version = std::max(s.sent_version, s.batch_version);
    if (alive && s.watch.bookmarks && now >= s.next_bookmark_ms) {
        s.next_bookmark_ms = now + options_.bookmark_interval_ms;
        std::string obj = "{\"kind\":\"" + s.watch.kind + "\",\"apiVersion\":\"" + s.watch.api_version +
                          "\",\"metadata\":{\"resourceVersion\":\"" + std::to_string(s.sent_version) + "\"}}";
        alive = send_frame(s, frame("BOOKMARK", obj));
    }
    return alive;
}

void WatchHub::run() {
    std::vector<Stream*> active;
    std::vector<Stream*> closed;
    std::vector<std::vector<EventPtr>> pending;
    std::vector<uint64_t> overflowed;
    const int wake_fd = wake_sock_.native_handle();
    while (running_.load()) {
        // Clear pending wake flag before inspecting queues so any event
        // posted concurrently sets wake_pending_ and sends a fresh wake byte.
        wake_pending_.store(false, std::memory_order_release);
        if (wake_fd >= 0) {
            char drain[32];
            while (wake_sock_.recv(drain, sizeof(drain)) > 0) {}
        }

        uint64_t now = osal::System::get_uptime_ms();

        // Snapshot the stream pointers and their pending events under the lock;
        // socket I/O happens outside it so store writers never wait on a client.
        // Out of memory, a stream whose events cannot be taken is told to
        // start over (410) rather than miss them.
        active.clear();
        closed.clear();
        overflowed.clear();
        bool reserved = true;
        {
            osal::LockGuard guard(mutex_);
            const size_t count = streams_.size();
            try {
                active.reserve(count);
                closed.reserve(count);
                if (pending.size() < count) pending.resize(count);
                overflowed.reserve(count);
            } catch (const std::bad_alloc&) {
                reserved = false;
            }
            for (size_t i = 0; reserved && i < count; ++i) {
                Stream& s = *streams_[i];
                auto& batch = pending[i];
                batch.clear();
                try {
                    batch.assign(s.queue.begin(), s.queue.end());
                    s.queue.clear();
                } catch (const std::bad_alloc&) {
                    s.overflow_at = latest_version_;
                    batch.clear();
                }
                active.push_back(&s);
                overflowed.push_back(s.overflow_at);
                s.overflow_at = 0;
                s.batch_version = latest_version_;
            }
        }
        if (!reserved) {
            osal::Thread::sleep_ms(options_.poll_interval_ms);
            continue;
        }

        size_t live = 0;
        for (size_t i = 0; i < active.size(); ++i) {
            Stream& s = *active[i];
            bool alive = false;
            try {
                alive = s.grant.valid() && serve(s, now, pending[i], overflowed[i]);
            } catch (const std::exception& e) {
                // Out of memory: the stream ends and its client watches again
                std::printf("[API] watch stream ended: %s\n", e.what());
            }
            pending[i].clear();
            if (alive && now >= s.deadline_ms) alive = false;   // client re-watches, as with kube-apiserver timeouts
            if (alive) active[live++] = &s;
            else closed.push_back(&s);
        }
        active.resize(live);

        auto drop_closed = [&]() {
            for (auto* stream : closed) {
                std::unique_ptr<Stream> dropping;
                {
                    osal::LockGuard guard(mutex_);
                    auto it = std::find_if(streams_.begin(), streams_.end(), [stream](const auto& s) { return s.get() == stream; });
                    if (it == streams_.end()) continue;
                    dropping = std::move(*it);
                    streams_.erase(it);
                }
                finish(*dropping);
                dropped_.fetch_add(1, std::memory_order_relaxed);
            }
            closed.clear();
        };

        drop_closed();

        // Wait on active stream sockets (for hang-up) and the loopback wake socket.
        // Skip sleeping if another event or stream arrived while we were serving.
        if (running_.load() && !wake_pending_.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            int maxfd = -1;
            if (wake_fd >= 0) {
                FD_SET(wake_fd, &rfds);
                maxfd = wake_fd;
            }
            for (Stream* s : active) {
                int fd = s->sock.native_handle();
                if (fd < 0) continue;
                FD_SET(fd, &rfds);
                if (fd > maxfd) maxfd = fd;
            }
            if (maxfd >= 0) {
                struct timeval tv;
                tv.tv_sec = static_cast<long>(options_.poll_interval_ms / 1000);
                tv.tv_usec = static_cast<int>(options_.poll_interval_ms % 1000) * 1000;
                int ready = ::select(maxfd + 1, &rfds, nullptr, nullptr, &tv);
                if (ready > 0) {
                    if (wake_fd >= 0 && FD_ISSET(wake_fd, &rfds)) {
                        char drain[32];
                        while (wake_sock_.recv(drain, sizeof(drain)) > 0) {}
                    }
                    for (Stream* s : active) {
                        int fd = s->sock.native_handle();
                        if (fd < 0 || !FD_ISSET(fd, &rfds)) continue;
                        char scratch[64];
                        ssize_t n = s->sock.recv(scratch, sizeof(scratch));
                        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                            closed.push_back(s);
                        }
                    }
                    drop_closed();
                }
            } else {
                osal::Thread::sleep_ms(options_.poll_interval_ms);
            }
        }
        osal::System::feed_watchdog();
    }
}

} // namespace kube32::api
