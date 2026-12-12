#include "models/rbac.hpp"
#include "models/label_selector.hpp"

namespace kube32::models {
namespace {

bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > 253 || name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c <= 32 || c == 127 || c == '/' || c == '%' || c == '?' || c == '#') return false;
    }
    return true;
}

bool valid_account(std::string_view name) {
    if (name.size() > 253) return false;
    for (;;) {
        const auto dot = name.find('.');
        if (!valid_namespace_name(name.substr(0, dot))) return false;
        if (dot == std::string_view::npos) return true;
        name.remove_prefix(dot + 1);
    }
}

bool strings(const JsonValue* items, bool allow_empty = false) {
    if (!items || !items->is_array() || items->arr_val.empty()) return false;
    for (const auto& item : items->arr_val)
        if (!item.is_string() || (!allow_empty && item.str_val.empty())) return false;
    return true;
}

bool contains(const JsonValue* items, std::string_view value, bool wildcard = true) {
    if (!items || !items->is_array()) return false;
    for (const auto& item : items->arr_val) {
        if (item.is_string() && (item.str_val == value || (wildcard && item.str_val == "*"))) return true;
    }
    return false;
}

bool matches_resource(std::string_view pattern, const ResourceAccess& request) {
    if (pattern == "*") return true;
    if (request.subresource.empty()) return pattern == request.resource;
    const auto slash = pattern.find('/');
    if (slash == std::string_view::npos || pattern.substr(slash + 1) != request.subresource) return false;
    const auto parent = pattern.substr(0, slash);
    return parent == "*" || parent == request.resource;
}

} // namespace

std::string validate_access_object(const JsonValue& doc, const JsonValue* previous) {
    const auto kind = doc.get_string("kind");
    const auto* meta = doc.get("metadata");
    if (!meta || !valid_name(meta->get_string("name"))) return "metadata.name must be a valid resource name";
    if (kind == "ServiceAccount") {
        if (!valid_account(meta->get_string("name"))) return "metadata.name must be a DNS subdomain";
        const auto* mount = doc.get("automountServiceAccountToken");
        if (mount && !mount->is_null() && (!mount->is_bool() || mount->bool_val))
            return "automountServiceAccountToken must be false or omitted. Use TokenRequest for API credentials";
        for (auto field : {"secrets", "imagePullSecrets"}) {
            const auto* list = doc.get(field);
            if (list && !list->is_null() && (!list->is_array() || !list->arr_val.empty()))
                return std::string(field) + " is not supported on ServiceAccounts";
        }
        return {};
    }
    if (kind == "Role") {
        const auto* rules = doc.get("rules");
        if (!rules || rules->is_null()) return {};
        if (!rules->is_array()) return "rules must be an array";
        for (const auto& rule : rules->arr_val) {
            if (!strings(rule.get("verbs")) || !strings(rule.get("apiGroups"), true) || !strings(rule.get("resources")))
                return "each rule requires non-empty verbs, apiGroups and resources lists";
            const auto* names = rule.get("resourceNames");
            if (names && !names->is_null() && (!names->is_array() || (!names->arr_val.empty() && !strings(names))))
                return "resourceNames must be an array of names";
            if (const auto* urls = rule.get("nonResourceURLs"); urls && !urls->is_null() &&
                (!urls->is_array() || !urls->arr_val.empty())) return "nonResourceURLs are not valid in a namespaced Role";
        }
        return {};
    }
    if (kind != "RoleBinding") return "unknown access control resource";
    const auto* role = doc.get("roleRef");
    if (!role || role->get_string("kind") != "Role" || role->get_string("apiGroup") != kRbacGroup ||
        !valid_name(role->get_string("name"))) return "roleRef must reference an rbac.authorization.k8s.io Role";
    if (previous) {
        const auto* old = previous->get("roleRef");
        if (!old || !json_equal(*old, *role)) return "roleRef is immutable";
    }
    const auto* subjects = doc.get("subjects");
    if (!subjects || subjects->is_null()) return {};
    if (!subjects->is_array()) return "subjects must be an array";
    for (const auto& subject : subjects->arr_val) {
        const auto* group = subject.get("apiGroup");
        if (subject.get_string("kind") != "ServiceAccount" || (group && (!group->is_string() || !group->str_val.empty())) ||
            !valid_account(subject.get_string("name")))
            return "each subject must reference a core ServiceAccount";
        const auto* ns = subject.get("namespace");
        if (ns && (!ns->is_string() || (!ns->str_val.empty() && !valid_namespace_name(ns->str_val))))
            return "invalid ServiceAccount namespace";
    }
    return {};
}

bool applies_to(const JsonValue& binding, std::string_view ns, std::string_view name) {
    const auto* meta = binding.get("metadata");
    const auto* subjects = binding.get("subjects");
    const auto* ref = binding.get("roleRef");
    if (!meta || deleting(meta) || !subjects || !ref || ref->get_string("kind") != "Role" ||
        ref->get_string("apiGroup") != kRbacGroup) return false;
    for (const auto& s : subjects->arr_val) {
        if (s.get_string("kind") != "ServiceAccount" || !s.get_string("apiGroup").empty() || s.get_string("name") != name) continue;
        auto subject_ns = s.get_string("namespace");
        if (subject_ns.empty()) subject_ns = meta->get_string("namespace");
        if (subject_ns == ns) return true;
    }
    return false;
}

bool administrator_only(const ResourceAccess& a) {
    // The board credential owns the trust boundary, even with a wildcard
    // Role. This subset has no bind, escalate or impersonate permissions.
    if (a.ns.empty() || ((a.group.empty() || a.group == "metrics.k8s.io") && a.resource == "nodes") ||
        (a.group.empty() && a.resource == "namespaces") ||
        (a.group == "kube32.io" && a.resource == "firmwarerollouts") ||
        a.group == "authentication.k8s.io" || a.group == "authorization.k8s.io") return true;
    if (a.group.empty() && a.resource == "serviceaccounts" && a.subresource == "token") return true;
    if (a.verb == "get" || a.verb == "list" || a.verb == "watch") return false;
    return a.group == kRbacGroup || (a.group.empty() && a.resource == "serviceaccounts") ||
           a.verb == "impersonate" || a.verb == "bind" || a.verb == "escalate";
}

bool rule_allows(const JsonValue& rule, const ResourceAccess& a) {
    if (a.verb.empty() || a.resource.empty() || !contains(rule.get("verbs"), a.verb) ||
        !contains(rule.get("apiGroups"), a.group)) return false;
    const auto* names = rule.get("resourceNames");
    if (names && !names->is_null()) {
        if (!names->is_array()) return false;
        if (!names->arr_val.empty() && (a.name.empty() || (a.verb == "create" && a.subresource.empty()) ||
            a.verb == "deletecollection" || !contains(names, a.name, false))) return false;
    }
    const auto* resources = rule.get("resources");
    if (!resources) return false;
    for (const auto& r : resources->arr_val) if (r.is_string() && matches_resource(r.str_val, a)) return true;
    return false;
}

} // namespace kube32::models
