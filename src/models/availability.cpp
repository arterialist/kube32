#include "models/availability.hpp"
#include "models/deployment.hpp"
#include "models/label_selector.hpp"
#include "models/managed_fields.hpp"
#include "models/statefulset.hpp"

namespace kube32::models {

bool valid_replica_count(const JsonValue& v) {
    return v.is_number() && v.number() >= 0 && v.number() <= INT32_MAX && v.number() == static_cast<int64_t>(v.number());
}

int set_workload_scale(JsonValue& doc, int32_t replicas, bool stateful, std::string_view manager,
                       std::string& error) {
    if (replicas < 0 || !doc.get("metadata")) {
        error = "invalid scale target";
        return 422;
    }
    if (doc.get_string("kind") == "ReplicaSet" && managed_replica_set(doc)) {
        error = "Scale the owning Deployment";
        return 422;
    }
    auto* spec = doc.get_mut("spec");
    if (!spec || !spec->is_object()) {
        JsonValue empty(JsonType::Object);
        doc.set("spec", std::move(empty));
        spec = doc.get_mut("spec");
    }
    if (!spec->get("replicas") || spec->get_int("replicas") != replicas) {
        if (int code = update_replica_owner(doc, manager, error)) return code;
        auto* meta = doc.get_mut("metadata");
        meta->set("generation", jnum(static_cast<double>(meta->get_int("generation", 1)) + 1));
    }
    spec->set("replicas", jnum(static_cast<double>(replicas)));
    if (stateful) {
        StatefulSetPolicy policy;
        error = statefulset_policy(doc, policy);
        if (!error.empty()) return 422;
    }
    return 0;
}

bool AvailabilityTarget::parse(const JsonValue& input, int64_t max_percent) {
    if (valid_replica_count(input)) {
        value = static_cast<int64_t>(input.number());
        percent = false;
        return true;
    }
    if (!input.is_string() || input.string().size() < 2 || input.string().back() != '%') return false;
    int64_t p = 0;
    for (size_t i = 0; i + 1 < input.string().size(); ++i) {
        const char c = input.string()[i];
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
        for (const auto& c : conditions->items()) {
            if (c.get_string("type") == "Ready") return c.get_string("status") == "True" ? &c : nullptr;
        }
    }
    return nullptr;
}

bool withdraw_pod_readiness(JsonValue& pod, uint64_t wall_ms, const char* message) {
    auto* st = pod.get_mut("status");
    auto* conditions = st ? st->get_mut("conditions") : nullptr;
    if (!conditions || !conditions->is_array() || st->get_string("phase") != "Running") return false;
    for (auto& c : conditions->mutable_items()) {
        if (c.get_string("type") != "Ready" || c.get_string("status") != "True") continue;
        c.set("status", jstr("False"));
        c.set("reason", jstr("NodeNotReady"));
        c.set("message", jstr(message));
        if (wall_ms) c.set("lastTransitionTime", jstr(format_rfc3339(wall_ms)));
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
    always_allow_unhealthy = policy && policy->is_string() && policy->string() == "AlwaysAllow";
    if (policy && !policy->is_null() && !always_allow_unhealthy &&
        (!policy->is_string() || policy->string() != "IfHealthyBudget"))
        return "spec.unhealthyPodEvictionPolicy: expected IfHealthyBudget or AlwaysAllow";
    std::string why;
    if (!validate_label_selector(spec->get("selector"), "spec.selector", why)) return why;
    return {};
}

} // namespace kube32::models
