#pragma once

#include "models/availability.hpp"

namespace kube32::models {

inline constexpr char kReplicaSets[] = "/registry/replicasets/";
inline constexpr char kDeploymentRevision[] = "deployment.kubernetes.io/revision";

// Admission and reconciliation share the same defaults and rounding rules.
// Counts are int32 in the API. Use int64 for percentages and surge sums.
struct DeploymentPolicy {
    int64_t replicas{1};
    int64_t surge{0};
    int64_t unavailable{0};
    int64_t history_limit{10};
    uint64_t min_ready_ms{0};
    uint64_t deadline_ms{600000};
    bool paused{false};
    bool recreate{false};
};

// Returns an empty string on success, otherwise a field-specific error.
std::string deployment_policy(const JsonValue& doc, DeploymentPolicy& out);

// A Deployment controlled its Pods directly before ReplicaSets. New Pods
// carry a secondary Deployment link next to the ReplicaSet controller.
const JsonValue* deployment_owner(const JsonValue& pod_metadata);

} // namespace kube32::models
