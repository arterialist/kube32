#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// Admission and reconciliation share the same defaults and rounding rules.
// Counts are int32 in the API. Use int64 for percentages and surge sums.
struct DeploymentPolicy {
    int64_t replicas{1};
    int64_t surge{0};
    int64_t unavailable{0};
    uint64_t min_ready_ms{0};
    uint64_t deadline_ms{600000};
    bool paused{false};
    bool recreate{false};
};

// Returns an empty string on success, otherwise a field-specific error.
std::string deployment_policy(const JsonValue& doc, DeploymentPolicy& out);
bool valid_replica_count(const JsonValue& value);

} // namespace kube32::models
