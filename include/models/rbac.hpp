#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

inline constexpr char kServiceAccounts[] = "/registry/serviceaccounts/";
inline constexpr char kRoles[] = "/registry/roles/";
inline constexpr char kRoleBindings[] = "/registry/rolebindings/";
inline constexpr char kRbacGroup[] = "rbac.authorization.k8s.io";

struct ResourceAccess {
    std::string_view ns, verb, group, resource, subresource, name;
};

// The namespaced RBAC subset binds Roles to ServiceAccounts. Reject
// unsupported subject and role types before storing policy.
std::string validate_access_object(const JsonValue& doc, const JsonValue* previous = nullptr);
bool applies_to(const JsonValue& binding, std::string_view account_ns, std::string_view account_name);
bool rule_allows(const JsonValue& rule, const ResourceAccess& request);
bool administrator_only(const ResourceAccess& request);

} // namespace kube32::models
