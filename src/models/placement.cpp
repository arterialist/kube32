#include "models/placement.hpp"
#include "models/resources.hpp"
#include "models/label_selector.hpp"
#include "models/tolerations.hpp"

#include <charconv>
#include <cmath>

namespace kube32::models {
namespace {

constexpr auto kRequired = "requiredDuringSchedulingIgnoredDuringExecution";
constexpr auto kPreferred = "preferredDuringSchedulingIgnoredDuringExecution";

const JsonValue* field(const JsonValue& obj, const char* key) {
    const auto* v = obj.get(key);
    return v && !v->is_null() ? v : nullptr;
}

bool integer(const JsonValue* value, int64_t& result) {
    if (!value || !value->is_string() || value->string().empty()) return false;
    const auto& s = value->string();
    const auto end = s.data() + s.size();
    const auto parsed = std::from_chars(s.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool effect_known(const std::string& effect) {
    return effect == "NoExecute" || effect == "NoSchedule" || effect == "PreferNoSchedule";
}

std::string check_tolerations(const JsonValue& list) {
    if (!list.is_array()) return "tolerations must be an array";
    for (const auto& t : list.items()) {
        if (!t.is_object()) return "tolerations must contain objects";
        for (const char* field_name : {"key", "value", "operator", "effect"}) {
            if (const auto* v = field(t, field_name); v && !v->is_string())
                return std::string("tolerations.") + field_name + " must be a string";
        }
        const auto op = t.get_string("operator");
        const auto effect = t.get_string("effect");
        if (!effect.empty() && !effect_known(effect)) return "tolerations.effect is invalid";
        if (!op.empty() && op != "Equal" && op != "Exists") return "tolerations.operator must be Equal or Exists";
        if (t.get_string("key").empty() && op != "Exists") return "tolerations with an empty key require Exists";
        if (op == "Exists" && !t.get_string("value").empty()) return "tolerations with Exists cannot specify a value";
        if (const auto* seconds = field(t, "tolerationSeconds")) {
            if (effect != "NoExecute") return "tolerations.tolerationSeconds requires NoExecute";
            if (!seconds->is_number() || std::abs(seconds->number()) > 9007199254740991.0 ||
                seconds->number() != std::trunc(seconds->number()))
                return "tolerations.tolerationSeconds must be an integer";
        }
    }
    return {};
}

// These keys refine the selector with labels from the incoming Pod, such
// as pod-template-hash. A key can participate in only one requirement.
std::string check_selector_keys(const JsonValue& term, const JsonValue* selector, const char* key) {
    const auto* keys = field(term, key);
    if (!keys) return {};
    if (!keys->is_array()) return std::string(key) + " must be a list";
    if (!keys->items().empty() && !selector) return std::string(key) + " requires labelSelector";
    for (const auto& k : keys->items()) {
        if (!k.is_string() || k.string().empty()) return std::string(key) + " must contain nonempty label keys";
        if (selector_has_key(*selector, k.string())) return std::string(key) + " conflicts with labelSelector for " + k.string();
        for (const auto& prev : keys->items()) {
            if (&prev == &k) break;
            if (k.string() == prev.string()) return std::string(key) + " must contain unique keys";
        }
    }
    return {};
}

bool positive_int(const JsonValue* v) {
    return v && v->is_number() && v->number() >= 1 && v->number() <= INT32_MAX && v->number() == std::trunc(v->number());
}

std::string check_spread(const JsonValue& list) {
    if (!list.is_array()) return "topologySpreadConstraints must be an array";
    size_t i = 0;
    for (const auto& rule : list.items()) {
        const std::string path = "topologySpreadConstraints[" + std::to_string(i++) + "].";
        const auto key = rule.get_string("topologyKey");
        if (key.empty()) return path + "topologyKey is required";
        if (!positive_int(rule.get("maxSkew"))) return path + "maxSkew must be a positive integer";
        const auto action = rule.get_string("whenUnsatisfiable");
        if (action != "DoNotSchedule" && action != "ScheduleAnyway")
            return path + "whenUnsatisfiable must be DoNotSchedule or ScheduleAnyway";
        if (const auto* min = field(rule, "minDomains")) {
            if (!positive_int(min)) return path + "minDomains must be a positive integer";
            if (action != "DoNotSchedule") return path + "minDomains requires DoNotSchedule";
        }
        for (const auto* policy : {"nodeTaintsPolicy", "nodeAffinityPolicy"}) {
            if (const auto* v = field(rule, policy); v && v->string() != "Honor" && v->string() != "Ignore")
                return path + policy + " must be Honor or Ignore";
        }
        for (const auto& prev : list.items()) {
            if (&prev == &rule) break;
            if (key == prev.get_string("topologyKey") && action == prev.get_string("whenUnsatisfiable"))
                return path + "topologyKey and whenUnsatisfiable must be unique together";
        }
        const auto* selector = field(rule, "labelSelector");
        std::string why;
        if (!validate_label_selector(selector, path + "labelSelector", why)) return why;
        if (why = check_selector_keys(rule, selector, "matchLabelKeys"); !why.empty()) return path + why;
        if (field(rule, "mismatchLabelKeys")) return path + "mismatchLabelKeys is only supported for Pod affinity terms";
    }
    return {};
}

std::string check_peer_term(const JsonValue& term, const std::string& path) {
    if (!term.is_object()) return path + " must be an object";
    if (term.get_string("topologyKey").empty()) return path + ".topologyKey is required";
    const auto* selector = field(term, "labelSelector");
    std::string why;
    if (!validate_label_selector(selector, path + ".labelSelector", why) ||
        !validate_label_selector(field(term, "namespaceSelector"), path + ".namespaceSelector", why)) return why;
    if (const auto* list = field(term, "namespaces")) {
        if (!list->is_array()) return path + ".namespaces must be an array";
        for (const auto& ns : list->items()) {
            if (!ns.is_string() || !valid_namespace_name(ns.string()))
                return path + ".namespaces must contain namespace names";
        }
    }
    for (const auto* key : {"matchLabelKeys", "mismatchLabelKeys"}) {
        if (why = check_selector_keys(term, selector, key); !why.empty()) return path + "." + why;
    }
    const auto* same = field(term, "matchLabelKeys");
    const auto* other = field(term, "mismatchLabelKeys");
    if (same && other) {
        for (const auto& a : same->items()) for (const auto& b : other->items()) {
            if (a.string() == b.string()) return path + ".mismatchLabelKeys conflicts with matchLabelKeys for " + a.string();
        }
    }
    return {};
}

std::string check_peer_affinity(const JsonValue& affinity, const char* key) {
    const auto* peer = field(affinity, key);
    if (!peer) return {};
    const auto path = std::string("affinity.") + key;
    if (!peer->is_object()) return path + " must be an object";
    for (bool weighted : {false, true}) {
        const auto* phase = weighted ? kPreferred : kRequired;
        const auto* list = field(*peer, phase);
        if (!list) continue;
        const auto prefix = path + "." + phase;
        if (!list->is_array()) return prefix + " must be an array";
        size_t i = 0;
        for (const auto& item : list->items()) {
            const auto at = prefix + "[" + std::to_string(i++) + "]";
            const auto* term = weighted ? field(item, "podAffinityTerm") : &item;
            if (!term) return at + ".podAffinityTerm is required";
            if (weighted && (!positive_int(item.get("weight")) || item.get_int("weight") > 100))
                return at + ".weight must be an integer between 1 and 100";
            if (auto why = check_peer_term(*term, weighted ? at + ".podAffinityTerm" : at); !why.empty()) return why;
        }
    }
    return {};
}

const char* check_term(const JsonValue& term) {
    if (!term.is_object()) return "expected a node selector term";
    for (bool fields : {false, true}) {
        const auto* expressions = field(term, fields ? "matchFields" : "matchExpressions");
        if (!expressions) continue;
        if (!expressions->is_array()) return "matchExpressions and matchFields must be arrays";
        for (const auto& e : expressions->items()) {
            const auto key = e.get_string("key");
            const auto op = e.get_string("operator");
            if (key.empty()) return "selector key is required";
            const auto* values = field(e, "values");
            if (values && !values->is_array()) return "selector values must be an array";
            const auto count = values ? values->items().size() : 0;
            if (values) for (const auto& v : values->items()) {
                if (!v.is_string()) return "selector values must be strings";
            }
            if (fields) {
                if (key != "metadata.name" || (op != "In" && op != "NotIn") || count != 1)
                    return "matchFields accepts metadata.name with In or NotIn and one value";
            } else if (op == "In" || op == "NotIn") {
                if (!count) return "In and NotIn require one or more values";
            } else if (op == "Gt" || op == "Lt") {
                int64_t n = 0;
                if (count != 1 || !integer(&values->items().front(), n)) return "Gt and Lt require one integer string";
            } else if (op == "Exists" || op == "DoesNotExist") {
                if (count) return "Exists and DoesNotExist do not accept values";
            } else {
                return "unknown selector operator";
            }
        }
    }
    return nullptr;
}

bool matches_expression(const JsonValue& e, const JsonValue* actual) {
    const auto op = e.get_string("operator");
    if (op == "Exists") return actual != nullptr;
    if (op == "DoesNotExist") return actual == nullptr;
    const auto* values = e.get("values");
    if (!values || values->items().empty()) return false;
    if (op == "In" || op == "NotIn") {
        if (actual && actual->is_string()) {
            for (const auto& v : values->items()) if (v.is_string() && v.string() == actual->string()) return op == "In";
        }
        return op == "NotIn";
    }
    int64_t a = 0, b = 0;
    if (values->items().size() != 1 || !integer(actual, a) || !integer(&values->items().front(), b)) return false;
    return (op == "Gt" && a > b) || (op == "Lt" && a < b);
}

bool matches_term(const JsonValue& term, const JsonValue& meta) {
    bool any = false;
    const auto* labels = meta.get("labels");
    if (const auto* expr = field(term, "matchExpressions")) {
        for (const auto& e : expr->items()) {
            if (!matches_expression(e, labels ? labels->get(e.get_string("key")) : nullptr)) return false;
            any = true;
        }
    }
    if (const auto* fields = field(term, "matchFields")) {
        for (const auto& e : fields->items()) {
            if (e.get_string("key") != "metadata.name" || !matches_expression(e, meta.get("name"))) return false;
            any = true;
        }
    }
    return any;  // An empty NodeSelectorTerm matches no nodes.
}

const JsonValue* node_affinity(const JsonValue& pod_spec) {
    const auto* affinity = field(pod_spec, "affinity");
    return affinity ? field(*affinity, "nodeAffinity") : nullptr;
}

} // namespace

std::string validate_node_placement(const JsonValue& spec) {
    if (!spec.is_object() && !spec.is_null()) return "expected an object";
    if (const auto* v = field(spec, "unschedulable"); v && !v->is_bool()) return "unschedulable must be a boolean";
    const auto* taints = field(spec, "taints");
    if (!taints) return {};
    if (!taints->is_array()) return "taints must be an array";
    for (const auto& t : taints->items()) {
        if (t.get_string("key").empty()) return "taints.key is required";
        if (!effect_known(t.get_string("effect"))) return "taints.effect must be NoSchedule, PreferNoSchedule or NoExecute";
        if (const auto* v = field(t, "value"); v && !v->is_string()) return "taints.value must be a string";
        for (const auto& prev : taints->items()) {
            if (&t == &prev) break;
            if (t.get("key")->string() == prev.get("key")->string() && t.get("effect")->string() == prev.get("effect")->string())
                return "taints must have unique key and effect pairs";
        }
    }
    return {};
}

std::string validate_pod_placement(const JsonValue& spec) {
    if (auto why = validate_pod_resources(spec); !why.empty()) return why;
    if (const auto* sel = field(spec, "nodeSelector")) {
        if (!sel->is_object()) return "nodeSelector must be an object";
        for (const auto& [key, v] : sel->members()) {
            if (key.empty() || !v.is_string()) return "nodeSelector requires label keys and string values";
        }
    }
    if (const auto* list = field(spec, "tolerations")) {
        if (auto why = check_tolerations(*list); !why.empty()) return why;
    }
    if (const auto* spread = field(spec, "topologySpreadConstraints")) {
        if (auto why = check_spread(*spread); !why.empty()) return why;
    }
    const auto* affinity = field(spec, "affinity");
    if (!affinity) return {};
    if (!affinity->is_object()) return "affinity must be an object";
    for (const auto* key : {"podAffinity", "podAntiAffinity"}) {
        if (auto why = check_peer_affinity(*affinity, key); !why.empty()) return why;
    }
    const auto* na = node_affinity(spec);
    if (!na) return {};
    if (!na->is_object()) return "affinity.nodeAffinity must be an object";
    if (const auto* req = field(*na, kRequired)) {
        const auto* terms = field(*req, "nodeSelectorTerms");
        if (!terms || !terms->is_array() || terms->items().empty()) return "affinity.nodeAffinity requires at least one nodeSelectorTerm";
        for (const auto& term : terms->items()) {
            if (auto why = check_term(term)) return std::string("affinity.nodeAffinity.nodeSelectorTerms: ") + why;
        }
    }
    if (const auto* pref = field(*na, kPreferred)) {
        if (!pref->is_array()) return "affinity.nodeAffinity preferences must be an array";
        for (const auto& rule : pref->items()) {
            const auto* weight = rule.get("weight");
            if (!weight || !weight->is_number() || !(weight->number() >= 1 && weight->number() <= 100) ||
                weight->number() != std::trunc(weight->number()))
                return "affinity.nodeAffinity weight must be an integer between 1 and 100";
            const auto* term = rule.get("preference");
            if (!term) return "affinity.nodeAffinity preference is required";
            if (auto why = check_term(*term)) return std::string("affinity.nodeAffinity.preference: ") + why;
        }
    }
    return {};
}

bool matches_node_selector(const JsonValue& spec, const JsonValue& node) {
    const auto* meta = node.get("metadata");
    if (const auto* sel = field(spec, "nodeSelector")) {
        const auto* labels = meta ? meta->get("labels") : nullptr;
        for (const auto& [key, value] : sel->members()) {
            const auto* v = labels ? labels->get(key) : nullptr;
            if (!v || !v->is_string() || !value.is_string() || v->string() != value.string()) return false;
        }
    }
    const auto* na = node_affinity(spec);
    const auto* req = na ? field(*na, kRequired) : nullptr;
    if (!req) return true;
    const auto* terms = req->get("nodeSelectorTerms");
    if (!terms || !meta) return false;
    for (const auto& term : terms->items()) if (matches_term(term, *meta)) return true;
    return false;
}

int64_t node_affinity_score(const JsonValue& spec, const JsonValue& node) {
    const auto* na = node_affinity(spec);
    const auto* pref = na ? field(*na, kPreferred) : nullptr;
    const auto* meta = node.get("metadata");
    int64_t score = 0;
    if (pref && meta) for (const auto& rule : pref->items()) {
        const auto* term = rule.get("preference");
        const auto* w = rule.get("weight");
        if (term && w && w->number() >= 1 && w->number() <= 100 && matches_term(*term, *meta))
            score += static_cast<int64_t>(w->number());
    }
    return score;
}

TaintMatch match_taints(const JsonValue& pod_spec, const JsonValue& node) {
    TaintMatch result;
    const auto* spec = node.get("spec");
    const auto* taints = spec ? spec->get("taints") : nullptr;
    if (!taints) return result;
    const auto* list = pod_spec.get("tolerations");
    for (const auto& taint : taints->items()) {
        bool tolerates = false;
        if (list) for (const auto& t : list->items()) {
            if (tolerates_taint(t, taint)) { tolerates = true; break; }
        }
        if (tolerates) continue;
        const auto effect = taint.get_string("effect");
        if (effect == "PreferNoSchedule") ++result.avoid;
        else if (effect == "NoSchedule" || effect == "NoExecute") {
            // NoExecute takes precedence for a DaemonSet with existing Pods.
            if (!result.blocking || effect == "NoExecute") result.blocking = &taint;
            if (effect == "NoExecute") break;
        }
    }
    return result;
}

bool tolerates_cordon(const JsonValue& spec) {
    const auto* list = spec.get("tolerations");
    if (!list) return false;
    for (const auto& t : list->items()) {
        if (tolerates_taint(t, "node.kubernetes.io/unschedulable", "", "NoSchedule")) return true;
    }
    return false;
}

} // namespace kube32::models
