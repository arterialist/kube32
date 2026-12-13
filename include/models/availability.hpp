#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// Kubernetes uses int32 counts, and percentage rounding depends on the
// operation. Keep the percentage intact until the desired scale is known.
struct AvailabilityTarget {
    int64_t value{0};
    bool percent{false};

    bool parse(const JsonValue& input, int64_t max_percent = 100);
    int64_t count(int64_t replicas, bool round_up) const {
        return percent ? (replicas * value + (round_up ? 99 : 0)) / 100 : value;
    }
};

bool valid_replica_count(const JsonValue& value);
// Both Scale updates and automatic scaling use the same generation and
// ordinal checks. Return zero or the HTTP status of the failed admission.
// The caller discards the draft on error.
int set_workload_scale(JsonValue& draft, int32_t replicas, bool stateful, std::string_view manager,
                       std::string& error);
const JsonValue* pod_ready_condition(const JsonValue& pod);

// Losing contact withdraws traffic while retaining the binding. Only a
// fresh report from the kubelet may restore readiness.
bool withdraw_pod_readiness(JsonValue& pod, uint64_t wall_ms, const char* message);

struct DisruptionBudget {
    AvailabilityTarget target;
    bool maximum_unavailable{false};
    bool always_allow_unhealthy{false};

    bool needs_scale() const { return maximum_unavailable || target.percent; }
    // An empty string on success, a field-specific admission error otherwise.
    std::string parse(const JsonValue& doc);
};

} // namespace kube32::models
