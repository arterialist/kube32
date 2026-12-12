#pragma once

#include "models/availability.hpp"

namespace kube32::models {

inline constexpr char kControllerRevisions[] = "/registry/controllerrevisions/";
inline constexpr char kRevisionLabel[] = "controller-revision-hash";

// The number of eligible boards can change during an update. Resolve
// percentages against the current set on each controller pass.
struct DaemonSetPolicy {
    AvailabilityTarget unavailable{1, false};
    AvailabilityTarget surge;
    uint64_t min_ready_ms{0};
    int64_t history_limit{10};
    bool on_delete{false};
};

std::string daemonset_policy(const JsonValue& doc, DaemonSetPolicy& out, const JsonValue* old = nullptr);
bool default_daemonset(JsonValue& doc);

} // namespace kube32::models
