#include "models/placement.hpp"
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
    if (!value || !value->is_string() || value->str_val.empty()) return false;
    const auto& s = value->str_val;
    const auto end = s.data() + s.size();
    const auto parsed = std::from_chars(s.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool effect_known(const std::string& effect) {
    return effect == "NoExecute" || effect == "NoSchedule" || effect == "PreferNoSchedule";
}

std::string check_tolerations(const JsonValue& list) {
    if (!list.is_array()) return "tolerations must be an array";
    for (const auto& t : list.arr_val) {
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
            if (!seconds->is_number() || std::abs(seconds->num_val) > 9007199254740991.0 ||
                seconds->num_val != std::trunc(seconds->num_val))
                return "tolerations.tolerationSeconds must be an integer";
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
        for (const auto& e : expressions->arr_val) {
            const auto key = e.get_string("key");
            const auto op = e.get_string("operator");
            if (key.empty()) return "selector key is required";
            const auto* values = field(e, "values");
            if (values && !values->is_array()) return "selector values must be an array";
            const auto count = values ? values->arr_val.size() : 0;
            if (values) for (const auto& v : values->arr_val) {
                if (!v.is_string()) return "selector values must be strings";
            }
            if (fields) {
                if (key != "metadata.name" || (op != "In" && op != "NotIn") || count != 1)
                    return "matchFields accepts metadata.name with In or NotIn and one value";
            } else if (op == "In" || op == "NotIn") {
                if (!count) return "In and NotIn require one or more values";
            } else if (op == "Gt" || op == "Lt") {
                int64_t n = 0;
                if (count != 1 || !integer(&values->arr_val.front(), n)) return "Gt and Lt require one integer string";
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
    if (!values || values->arr_val.empty()) return false;
    if (op == "In" || op == "NotIn") {
        if (actual && actual->is_string()) {
            for (const auto& v : values->arr_val) if (v.is_string() && v.str_val == actual->str_val) return op == "In";
        }
        return op == "NotIn";
    }
    int64_t a = 0, b = 0;
    if (values->arr_val.size() != 1 || !integer(actual, a) || !integer(&values->arr_val.front(), b)) return false;
    return (op == "Gt" && a > b) || (op == "Lt" && a < b);
}

bool matches_term(const JsonValue& term, const JsonValue& meta) {
    bool any = false;
    const auto* labels = meta.get("labels");
    if (const auto* expr = field(term, "matchExpressions")) {
        for (const auto& e : expr->arr_val) {
            if (!matches_expression(e, labels ? labels->get(e.get_string("key")) : nullptr)) return false;
            any = true;
        }
    }
    if (const auto* fields = field(term, "matchFields")) {
        for (const auto& e : fields->arr_val) {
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
    for (const auto& t : taints->arr_val) {
        if (t.get_string("key").empty()) return "taints.key is required";
        if (!effect_known(t.get_string("effect"))) return "taints.effect must be NoSchedule, PreferNoSchedule or NoExecute";
        if (const auto* v = field(t, "value"); v && !v->is_string()) return "taints.value must be a string";
        for (const auto& prev : taints->arr_val) {
            if (&t == &prev) break;
            if (t.get("key")->str_val == prev.get("key")->str_val && t.get("effect")->str_val == prev.get("effect")->str_val)
                return "taints must have unique key and effect pairs";
        }
    }
    return {};
}

std::string validate_pod_placement(const JsonValue& spec) {
    if (const auto* sel = field(spec, "nodeSelector")) {
        if (!sel->is_object()) return "nodeSelector must be an object";
        for (const auto& [key, v] : sel->obj_val) {
            if (key.empty() || !v.is_string()) return "nodeSelector requires label keys and string values";
        }
    }
    if (const auto* list = field(spec, "tolerations")) {
        if (auto why = check_tolerations(*list); !why.empty()) return why;
    }
    const auto* affinity = field(spec, "affinity");
    if (!affinity) return {};
    if (!affinity->is_object()) return "affinity must be an object";
    const auto* na = node_affinity(spec);
    if (!na) return {};
    if (!na->is_object()) return "affinity.nodeAffinity must be an object";
    if (const auto* req = field(*na, kRequired)) {
        const auto* terms = field(*req, "nodeSelectorTerms");
        if (!terms || !terms->is_array() || terms->arr_val.empty()) return "affinity.nodeAffinity requires at least one nodeSelectorTerm";
        for (const auto& term : terms->arr_val) {
            if (auto why = check_term(term)) return std::string("affinity.nodeAffinity.nodeSelectorTerms: ") + why;
        }
    }
    if (const auto* pref = field(*na, kPreferred)) {
        if (!pref->is_array()) return "affinity.nodeAffinity preferences must be an array";
        for (const auto& rule : pref->arr_val) {
            const auto* weight = rule.get("weight");
            if (!weight || !weight->is_number() || !(weight->num_val >= 1 && weight->num_val <= 100) ||
                weight->num_val != std::trunc(weight->num_val))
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
        for (const auto& [key, value] : sel->obj_val) {
            const auto* v = labels ? labels->get(key) : nullptr;
            if (!v || !v->is_string() || !value.is_string() || v->str_val != value.str_val) return false;
        }
    }
    const auto* na = node_affinity(spec);
    const auto* req = na ? field(*na, kRequired) : nullptr;
    if (!req) return true;
    const auto* terms = req->get("nodeSelectorTerms");
    if (!terms || !meta) return false;
    for (const auto& term : terms->arr_val) if (matches_term(term, *meta)) return true;
    return false;
}

int64_t node_affinity_score(const JsonValue& spec, const JsonValue& node) {
    const auto* na = node_affinity(spec);
    const auto* pref = na ? field(*na, kPreferred) : nullptr;
    const auto* meta = node.get("metadata");
    int64_t score = 0;
    if (pref && meta) for (const auto& rule : pref->arr_val) {
        const auto* term = rule.get("preference");
        const auto* w = rule.get("weight");
        if (term && w && w->num_val >= 1 && w->num_val <= 100 && matches_term(*term, *meta))
            score += static_cast<int64_t>(w->num_val);
    }
    return score;
}

TaintMatch match_taints(const JsonValue& pod_spec, const JsonValue& node) {
    TaintMatch result;
    const auto* spec = node.get("spec");
    const auto* taints = spec ? spec->get("taints") : nullptr;
    if (!taints) return result;
    const auto* list = pod_spec.get("tolerations");
    for (const auto& taint : taints->arr_val) {
        bool tolerates = false;
        if (list) for (const auto& t : list->arr_val) {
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
    for (const auto& t : list->arr_val) {
        if (tolerates_taint(t, "node.kubernetes.io/unschedulable", "", "NoSchedule")) return true;
    }
    return false;
}

} // namespace kube32::models
