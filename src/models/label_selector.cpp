#include "models/label_selector.hpp"

namespace kube32::models {

bool valid_namespace_name(std::string_view name) {
    return !name.empty() && name.size() <= 63 && name.front() != '-' && name.back() != '-' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string_view::npos;
}

bool valid_dns_subdomain(std::string_view name) {
    if (name.size() > 253) return false;
    for (;;) {
        const auto dot = name.find('.');
        if (!valid_namespace_name(name.substr(0, dot))) return false;
        if (dot == name.npos) return true;
        name.remove_prefix(dot + 1);
    }
}

bool validate_label_selector(const JsonValue* sel, const std::string& field, std::string& why) {
    auto fail = [](std::string& error, std::initializer_list<std::string_view> parts) {
        error.clear();
        for (auto part : parts) error.append(part);
        return false;
    };
    if (!sel || sel->is_null()) return true;
    if (!sel->is_object()) return fail(why, {field, ": must be an object"});
    if (const JsonValue* ml = sel->get("matchLabels"); ml && !ml->is_null()) {
        if (!ml->is_object()) return fail(why, {field, ".matchLabels: must be an object"});
        for (const auto& kv : ml->members()) {
            if (kv.first.empty()) return fail(why, {field, ".matchLabels: empty key"});
            if (!kv.second.is_string()) return fail(why, {field, ".matchLabels[", kv.first, "]: must be a string"});
        }
    }
    if (const JsonValue* me = sel->get("matchExpressions"); me && !me->is_null()) {
        if (!me->is_array()) return fail(why, {field, ".matchExpressions: must be a list"});
        for (size_t i = 0; i < me->items().size(); ++i) {
            const JsonValue& e = me->items()[i];
            const std::string at = field + ".matchExpressions[" + std::to_string(i) + "]";
            const std::string op = e.get_string("operator", "");
            const JsonValue* values = e.get("values");
            if (values && !values->is_null()) {
                if (!values->is_array()) return fail(why, {at, ".values: must be a list"});
                for (const auto& value : values->items()) {
                    if (!value.is_string()) return fail(why, {at, ".values: must contain strings"});
                }
            }
            const size_t n = (values && values->is_array()) ? values->items().size() : 0;
            if (e.get_string("key", "").empty()) return fail(why, {at, ".key: Required value"});
            if (op == "In" || op == "NotIn") {
                if (n == 0) return fail(why, {at, ".values: Required value: must be specified when `operator` is 'In' or 'NotIn'"});
            } else if (op == "Exists" || op == "DoesNotExist") {
                if (n != 0) return fail(why, {at, ".values: Forbidden: may not be specified when `operator` is 'Exists' or 'DoesNotExist'"});
            } else {
                return fail(why, {at, ".operator: Invalid value: \"", op, "\": not a valid selector operator"});
            }
        }
    }
    return true;
}

bool selector_has_key(const JsonValue& selector, std::string_view key) {
    if (const auto* pairs = selector.get("matchLabels"); pairs && pairs->get(key)) return true;
    if (const auto* expr = selector.get("matchExpressions")) {
        for (const auto& e : expr->items()) if (e.get_string("key") == key) return true;
    }
    return false;
}

std::string workload_selector(const JsonValue& spec, const JsonValue* meta, const JsonValue* old,
                              std::string_view revision_label) {
    // Older kube32 manifests omit the selector and use owner references
    // only. When supplied, the selector is part of the controller identity.
    const auto* selector = spec.get("selector");
    const auto* before = old ? old->get("spec") : nullptr;
    const auto* prior = before ? before->get("selector") : nullptr;
    if (prior && (!selector || !json_equal(*prior, *selector))) return "spec.selector is immutable";
    if (selector) {
        std::string error;
        if (!validate_label_selector(selector, "spec.selector", error)) return error;
        const auto* labels = selector->get("matchLabels");
        const auto* expressions = selector->get("matchExpressions");
        if ((!labels || labels->members().empty()) && (!expressions || expressions->items().empty()))
            return "spec.selector may not be empty";
        if (!revision_label.empty() && selector_has_key(*selector, revision_label))
            return "spec.selector cannot select the controller's revision label";
        if (!matches_labels(selector, meta ? meta->get("labels") : nullptr))
            return "spec.selector must match spec.template.metadata.labels";
    }
    return {};
}

bool matches_labels(const JsonValue* selector, const JsonValue* labels) {
    if (!selector || !selector->is_object()) return false;
    if (const auto* pairs = selector->get("matchLabels")) {
        for (const auto& [key, want] : pairs->members()) {
            const auto* v = labels ? labels->get(key) : nullptr;
            if (!v || !v->is_string() || !want.is_string() || v->string() != want.string()) return false;
        }
    }
    if (const auto* expr = selector->get("matchExpressions")) {
        for (const auto& e : expr->items()) {
            const auto* key = e.get("key");
            if (!key || !key->is_string()) return false;
            const auto* v = labels ? labels->get(key->string()) : nullptr;
            const auto op = e.get_string("operator");
            if (op == "Exists" || op == "DoesNotExist") {
                if ((op == "Exists") != (v != nullptr)) return false;
            } else if (op == "In" || op == "NotIn") {
                const auto* list = e.get("values");
                if (!list || list->items().empty()) return false;
                bool found = false;
                if (v && v->is_string()) {
                    for (const auto& item : list->items()) {
                        if (item.is_string() && item.string() == v->string()) { found = true; break; }
                    }
                }
                if ((op == "In") != found) return false;
            } else return false;
        }
    }
    return true;
}

} // namespace kube32::models
