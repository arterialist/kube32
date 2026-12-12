#pragma once

#include "models/finalizers.hpp"
#include "storage/store.hpp"

namespace kube32::controller {

// For objects otherwise eligible for immediate collection. Live, bound
// Pods must first go through graceful deletion on their assigned kubelet.
storage::Status remove_or_hold(storage::Store& store, const std::string& key, uint64_t version,
                               models::JsonValue& doc, bool* retained = nullptr, const char* stop_reason = nullptr);

// Re-read a compact controller snapshot. True only after actual removal.
bool collect_resource(storage::Store& store, const std::string& key, uint64_t version);

} // namespace kube32::controller
