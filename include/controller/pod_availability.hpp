#pragma once

#include "controller/reconcile_trigger.hpp"

namespace kube32::controller {

// One monotonic timer per continuously Ready Pod with minReadySeconds.
// No wall-clock subtraction: NTP corrections cannot accelerate a rollout.
class PodAvailability {
public:
    static uint64_t identity(const std::string& key, const models::JsonValue& meta,
                             const models::JsonValue& ready, uint64_t version) {
        auto transition = ready.get_string("lastTransitionTime");
        // Without a clock a write may have hidden a probe failure and
        // recovery between passes. Start a fresh observation on that write.
        if (transition.empty()) transition = std::to_string(version);
        return ReconcileTrigger::hash({key, meta.get_string("uid"), transition});
    }

    bool available(uint64_t id, uint64_t now_ms, uint64_t min_ready_ms, ReconcileTrigger& trigger) {
        if (!min_ready_ms) return true;
        auto& window = windows_.try_emplace(id, Window{now_ms}).first->second;
        window.seen = true;
        const auto deadline = window.start_ms + min_ready_ms;
        if (now_ms >= deadline) return true;
        trigger.wake_at(deadline);
        return false;
    }

    void finish_pass() {
        for (auto it = windows_.begin(); it != windows_.end();) {
            if (!it->second.seen) it = windows_.erase(it);
            else {
                it->second.seen = false;
                ++it;
            }
        }
    }

private:
    struct Window {
        uint64_t start_ms;
        bool seen{false};
    };
    std::map<uint64_t, Window> windows_;
};

} // namespace kube32::controller
