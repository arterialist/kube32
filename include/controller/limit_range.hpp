#pragma once

#include "controller/namespaced_resources.hpp"
#include "storage/store.hpp"

namespace kube32::scheduler { class Scheduler; }

namespace kube32::controller {

// Store the effective defaults so a GET shows the exact policy.
storage::Status prepare_limit_range(models::JsonValue& object);

// Fill spec.overhead from the local module or the reported size of
// modules present only on other boards. Also used after a Pod edit.
void set_admitted_overhead(storage::Store& store, models::JsonValue& pod);

// The API and all workload controllers use the same ordering. Default
// the container resources before the runtime or scheduler sizes a Pod.
storage::Status create_admitted_pod(storage::Store& store, scheduler::Scheduler* scheduler,
                                   const std::string& key, models::JsonValue&& pod,
                                   std::string* response = nullptr, uint64_t* version = nullptr,
                                   bool bind = true);

// Check the current policy inside the write lock. Status updates and
// scheduling an already admitted Pod do not apply new constraints to it.
storage::Status check_limit_ranges(storage::Store& store, const NamespacedKey& scope,
                                  const std::string& key, const std::string& json, bool exists);

} // namespace kube32::controller
