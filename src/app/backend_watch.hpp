#pragma once

#include "models/kube_models.hpp"
#include "osal/mutex.hpp"
#include "storage/store.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <new>

namespace kube32::app {

// A revision is read before a lookup. A slow lookup can never publish
// over a newer one after a watch has invalidated its inputs. Callbacks
// already copied by the store may run after unwatch, so own their state.
class BackendWatch {
public:
    ~BackendWatch() { stop(); }

    void start(storage::Store& store, bool ingress = false) {
        stop();
        store_ = &store;
        auto state = state_;
        auto changed = [state](const storage::WatchEvent&) { ++state->revision; };
        for (const auto* prefix : {"/registry/services/", "/registry/pods/", "/registry/devices/"})
            watches_.push_back(store.watch(prefix, changed));
        if (ingress) watches_.push_back(store.watch("/registry/ingresses/", changed));
        watches_.push_back(store.watch("/registry/nodes/", [state](const storage::WatchEvent& event) {
            state->node_changed(event);
        }));
        ++state->revision;
    }

    void stop() {
        for (uint32_t id : watches_) store_->unwatch(id);
        watches_.clear();
        store_ = nullptr;
    }

    uint32_t revision() const { return state_->revision.load(); }

private:
    struct Listener { uint64_t version; uint16_t port; };
    struct State {
        std::atomic<uint32_t> revision{1};
        osal::Mutex mutex;
        std::map<std::string, Listener> nodes;

        // Routine heartbeats do not change the Pod HTTP listener. Avoid
        // flushing every Service in the cluster on each heartbeat.
        void node_changed(const storage::WatchEvent& event) {
            osal::LockGuard guard(mutex);
            auto it = nodes.find(event.key);
            if (it != nodes.end() && event.resource_version && event.resource_version <= it->second.version) return;
            if (event.type == storage::WatchEventType::Deleted) {
                if (it != nodes.end()) nodes.erase(it);
            } else {
                try {
                    models::JsonValue doc;
                    std::string err;
                    if (models::parse_json(event.json, doc, err)) {
                        Listener next{event.resource_version, models::node_pod_port(doc)};
                        const bool same = it != nodes.end() && next.port == it->second.port;
                        nodes[event.key] = next;
                        if (same && event.type == storage::WatchEventType::Modified) return;
                    } else if (it != nodes.end()) nodes.erase(it);
                } catch (const std::bad_alloc&) {
                    // A missed observation also invalidates the old port.
                    nodes.erase(event.key);
                }
            }
            ++revision;
        }
    };
    std::shared_ptr<State> state_{std::make_shared<State>()};
    storage::Store* store_{nullptr};
    std::vector<uint32_t> watches_;
};

} // namespace kube32::app
