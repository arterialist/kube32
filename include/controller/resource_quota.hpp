#pragma once

#include "controller/namespaced_resources.hpp"
#include "storage/store.hpp"

namespace kube32::controller {

// Validate and normalize the hard limits. Only the controller owns status.
storage::Status prepare_quota(storage::Store& store, models::JsonValue& quota, bool creating);

// Checked under the registry lock on real writes. The dry-run view calls
// the same evaluator, without reserving any capacity.
storage::Status check_quota(storage::Store& store, const NamespacedKey& scope, const std::string& key,
                            const std::string& json, bool exists);

// Refresh status from live objects, never from a running counter. A change
// to projected status cannot open capacity and a reboot needs no replay.
bool reconcile_quotas(storage::Store& store);

} // namespace kube32::controller
