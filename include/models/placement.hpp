#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// All paths in validation errors start at the supplied spec.
std::string validate_pod_placement(const JsonValue& spec);
std::string validate_node_placement(const JsonValue& spec);

// Shared by the scheduler and DaemonSet controller. The latter must avoid
// creating a Pod for each Node that can never satisfy its Pod template.
bool matches_node_selector(const JsonValue& pod_spec, const JsonValue& node);
int64_t node_affinity_score(const JsonValue& pod_spec, const JsonValue& node);

struct TaintMatch {
    const JsonValue* blocking{nullptr};   // borrows the first untolerated hard taint
    unsigned avoid{0};                  // untolerated PreferNoSchedule taints
};

TaintMatch match_taints(const JsonValue& pod_spec, const JsonValue& node);
bool tolerates_cordon(const JsonValue& pod_spec);

} // namespace kube32::models
