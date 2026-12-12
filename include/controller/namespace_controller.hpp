#pragma once

#include "models/kube_models.hpp"
#include "storage/store.hpp"

namespace kube32::controller {

inline constexpr char kNamespaceRoot[] = "/registry/namespaces/";

// Called after journal recovery, before any controllers can create objects.
// Idempotent for hosts that also construct the API handler directly.
storage::Status initialize_namespaces(storage::Store& store);
bool protected_namespace(std::string_view name);
storage::Status check_namespace(storage::Store& store, std::string_view ns);
storage::Status admit_namespaced_write(storage::Store& store, const std::string& key, const std::string& json, bool exists);

// Namespace phases and the built-in finalizer belong to the server.
// A non-empty result describes an invalid user-supplied finalizer.
std::string prepare_namespace(models::JsonValue& doc);
bool terminating_namespace(const models::JsonValue& doc);
void mark_namespace_deleting(models::JsonValue& doc);
std::string update_namespace(const models::JsonValue& old, models::JsonValue& next, bool finalize);

// One bounded pass on the workload controller's task. True requests a
// follow-up pass, including while waiting for other controllers to finish.
bool reconcile_namespaces(storage::Store& store);

} // namespace kube32::controller
