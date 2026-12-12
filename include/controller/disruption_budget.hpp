#pragma once

#include "models/kube_models.hpp"
#include "storage/store.hpp"

namespace kube32::controller {

inline constexpr const char* kBudgetPrefix = "/registry/poddisruptionbudgets/";

// A drain must use a fresh count, including moves accepted since the last
// controller pass. The API serializes this check with recording the move or
// marking the Pod for deletion.
struct EvictionCheck {
    enum Result { Allow, InProgress, Exhausted, Overlap, Unavailable };
    Result result{Allow};
    std::string message;
};

EvictionCheck check_eviction(storage::Store& store, const std::string& ns, const models::JsonValue& pod);

// Run on the existing workload task. Returns whether Pod, Deployment and
// Checkpoint changes should wake the task for budget accounting.
bool reconcile_disruption_budgets(storage::Store& store);

} // namespace kube32::controller
