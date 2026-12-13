#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// Work on a private draft, between the versioned read and admission. A
// failed draft must be discarded. The owner records live in the same
// journal entry as the fields they describe.
struct ApplyOptions {
    std::string manager;
    bool force{false};
};

bool valid_field_manager(std::string_view name);

// The caller checks type, name, namespace, UID and resourceVersion against
// the request path and the object it read. Status belongs to the controller.
// Returns zero on success, otherwise an HTTP status and a diagnostic.
int apply_fields(JsonValue& draft, const JsonValue& intent, const ApplyOptions& options,
                 std::string& error, std::string& conflict_field);

// Ordinary updates take ownership of changed fields without a conflict.
// Avoid adding tracking metadata to untracked objects on embedded nodes.
int update_fields(const JsonValue& before, JsonValue& draft, std::string_view manager, std::string& error);

// Controllers and the scale subresource change only spec.replicas. Transfer
// that field without walking the Pod template on the controller's stack.
int update_replica_owner(JsonValue& draft, std::string_view manager, std::string& error);

} // namespace kube32::models
