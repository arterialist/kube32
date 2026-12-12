#pragma once

#include "models/kube_models.hpp"
#include "storage/store.hpp"

#include <set>
#include <string>

namespace kube32::controller {

// Publish the template before creating or replacing Pods. Only revision
// identities and versions are retained between visits to the store.
storage::Status record_controller_revision(storage::Store& store, const models::JsonValue& owner,
                                           const std::string& kind, int64_t history_limit,
                                           const std::set<std::string>& in_use, std::string& hash);

void collect_controller_revisions(storage::Store& store, const std::string& kind,
                                  const std::set<std::string>& live_uids);

} // namespace kube32::controller
