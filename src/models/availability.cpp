#include "models/availability.hpp"
#include "models/label_selector.hpp"
#include "models/statefulset.hpp"

namespace kube32::models {

bool valid_replica_count(const JsonValue& v) {
    return v.is_number() && v.num_val >= 0 && v.num_val <= INT32_MAX && v.num_val == static_cast<int64_t>(v.num_val);
}

std::string set_workload_scale(JsonValue& doc, int32_t replicas, bool stateful) {
    if (replicas < 0 || !doc.get("metadata")) return "invalid scale target";
    auto* spec = doc.get_mut("spec");
    if (!spec || !spec->is_object()) {
        JsonValue empty;
        empty.type = JsonType::Object;
        doc.set("spec", std::move(empty));
        spec = doc.get_mut("spec");
    }
    if (!spec->get("replicas") || spec->get_int("replicas") != replicas) {
        auto* meta = doc.get_mut("metadata");
        meta->set("generation", {JsonType::Number, false, static_cast<double>(meta->get_int("generation", 1)) + 1, {}, {}, {}});
    }
    spec->set("replicas", {JsonType::Number, false, static_cast<double>(replicas), {}, {}, {}});
    if (stateful) {
        StatefulSetPolicy policy;
        return statefulset_policy(doc, policy);
    }
    return {};
}

bool AvailabilityTarget::parse(const JsonValue& input, int64_t max_percent) {
    if (valid_replica_count(input)) {
        value = static_cast<int64_t>(input.num_val);
        percent = false;
        return true;
    }
    if (!input.is_string() || input.str_val.size() < 2 || input.str_val.back() != '%') return false;
    int64_t p = 0;
    for (size_t i = 0; i + 1 < input.str_val.size(); ++i) {
        const char c = input.str_val[i];
        if (c < '0' || c > '9') return false;
        p = p * 10 + (c - '0');
        if (p > max_percent) return false;
    }
    value = p;
    percent = true;
    return true;
}

const JsonValue* pod_ready_condition(const JsonValue& pod) {
    const auto* st = pod.get("status");
    if (!st || st->get_string("phase") != "Running") return nullptr;
    if (const auto* conditions = st->get("conditions")) {
        for (const auto& c : conditions->arr_val) {
            if (c.get_string("type") == "Ready") return c.get_string("status") == "True" ? &c : nullptr;
        }
    }
    return nullptr;
}

bool withdraw_pod_readiness(JsonValue& pod, uint64_t wall_ms, const char* message) {
    auto* st = pod.get_mut("status");
    auto* conditions = st ? st->get_mut("conditions") : nullptr;
    if (!conditions || st->get_string("phase") != "Running") return false;
    auto text = [](const std::string& s) { return JsonValue{JsonType::String, false, 0, s, {}, {}}; };
    for (auto& c : conditions->arr_val) {
        if (c.get_string("type") != "Ready" || c.get_string("status") != "True") continue;
        c.set("status", text("False"));
        c.set("reason", text("NodeNotReady"));
        c.set("message", text(message));
        if (wall_ms) c.set("lastTransitionTime", text(format_rfc3339(wall_ms)));
        else c.remove("lastTransitionTime");
        return true;
    }
    return false;
}

std::string DisruptionBudget::parse(const JsonValue& doc) {
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return "spec: expected an object";
    const auto* min = spec->get("minAvailable");
    const auto* max = spec->get("maxUnavailable");
    maximum_unavailable = max && !max->is_null();
    if (maximum_unavailable == (min && !min->is_null()))
        return "spec: set exactly one of minAvailable and maxUnavailable";
    if (!target.parse(maximum_unavailable ? *max : *min)) {
        return std::string(maximum_unavailable ? "spec.maxUnavailable" : "spec.minAvailable") +
               ": expected a non-negative integer or a percentage from 0% to 100%";
    }
    const auto* policy = spec->get("unhealthyPodEvictionPolicy");
    always_allow_unhealthy = policy && policy->is_string() && policy->str_val == "AlwaysAllow";
    if (policy && !policy->is_null() && !always_allow_unhealthy &&
        (!policy->is_string() || policy->str_val != "IfHealthyBudget"))
        return "spec.unhealthyPodEvictionPolicy: expected IfHealthyBudget or AlwaysAllow";
    std::string why;
    if (!validate_label_selector(spec->get("selector"), "spec.selector", why)) return why;
    return {};
}

} // namespace kube32::models
