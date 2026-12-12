#pragma once

#include "models/availability.hpp"

namespace kube32::models {

inline constexpr char kStatefulSets[] = "/registry/statefulsets/";
inline constexpr char kStatefulPodName[] = "statefulset.kubernetes.io/pod-name";
inline constexpr char kPodIndex[] = "apps.kubernetes.io/pod-index";
inline constexpr char kClaimOwner[] = "kube32.io/stateful-claim";

struct StatefulSetPolicy {
    int64_t replicas{1};
    int64_t start{0};
    int64_t partition{0};
    int64_t history_limit{10};
    uint64_t min_ready_ms{0};
    AvailabilityTarget unavailable{1, false};
    bool parallel{false};
    bool on_delete{false};
    std::string service;
    std::string claim;

    int64_t end() const { return start + replicas; }
};

void default_statefulset(JsonValue& doc);
std::string statefulset_policy(const JsonValue& doc, StatefulSetPolicy& out, const JsonValue* previous = nullptr);
// Empty for ordinary Pods. Preserve controller identity and binding
// across full updates as well as JSON and strategic merge patches.
std::vector<std::string> stateful_identity(const JsonValue& pod);

} // namespace kube32::models
