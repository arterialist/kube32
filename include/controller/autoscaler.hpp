#pragma once

#include "api/event_recorder.hpp"
#include "api/metrics_registry.hpp"
#include "controller/reconcile_trigger.hpp"
#include "models/autoscaler.hpp"

#include <map>

namespace kube32::controller {

// Runs on the workload thread. Only a change to the HPA itself or a
// reconciliation deadline needs to wake it. Samples stay in the registry.
class Autoscaler {
public:
    void reconcile(storage::Store& store, api::MetricsRegistry* metrics, api::EventRecorder& events,
                   ReconcileTrigger& trigger, uint64_t now_ms, uint64_t unix_ms);

private:
    struct Point {
        uint64_t at;
        int32_t value;
    };
    struct State {
        std::string uid, target, target_uid;
        uint64_t version{0}, due{0};
        bool seen{false}, ambiguous{false};
        std::vector<Point> recommendations; // consecutive equal values coalesce
        std::vector<Point> changes;         // signed deltas of committed scales
        void expire(const models::AutoscalerPolicy& policy, uint64_t now);
        int32_t stabilize(const models::AutoscalerPolicy& policy, uint64_t now, int32_t current, int32_t desired);
        int32_t limit(const models::AutoscalerPolicy& policy, uint64_t now, int32_t current, int32_t desired);
    };
    std::map<std::string, State> states_;
    void evaluate(storage::Store& store, api::MetricsRegistry* metrics, api::EventRecorder& events,
                  const std::string& key, State& state, uint64_t now_ms, uint64_t unix_ms);
};

} // namespace kube32::controller
