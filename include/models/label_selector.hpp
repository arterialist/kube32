#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// metav1.LabelSelector, shared by network policy and workload placement.
// An absent selector matches nothing. An empty object matches every label set.
bool validate_label_selector(const JsonValue* selector, const std::string& field, std::string& error);
bool matches_labels(const JsonValue* selector, const JsonValue* labels);
bool valid_namespace_name(std::string_view name);
bool valid_dns_subdomain(std::string_view name);

// A selector key bound to the incoming Pod's value must not also appear
// explicitly in the selector.
bool selector_has_key(const JsonValue& selector, std::string_view key);

// Validate the immutable selector against the Pod template. Controllers
// own the revision label and add it after admission.
std::string workload_selector(const JsonValue& spec, const JsonValue* meta, const JsonValue* old,
                              std::string_view revision_label);

} // namespace kube32::models
