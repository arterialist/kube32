#include "models/autoscaler.hpp"

#include "models/availability.hpp"
#include "models/label_selector.hpp"
#include "models/resources.hpp"
#include "models/statefulset.hpp"

namespace kube32::models {
namespace {

bool missing(const JsonValue* v) { return !v || v->is_null(); }

bool workload_name(std::string_view name) {
    if (name.size() > 253) return false;
    for (;;) {
        const auto dot = name.find('.');
        if (!valid_namespace_name(name.substr(0, dot))) return false;
        if (dot == name.npos) return true;
        name.remove_prefix(dot + 1);
    }
}

bool positive(const JsonValue* v) {
    return v && valid_replica_count(*v) && v->num_val > 0;
}

bool has_only(const JsonValue& obj, std::initializer_list<std::string_view> allowed) {
    if (!obj.is_object()) return false;
    for (const auto& [key, value] : obj.obj_val) {
        if (value.is_null()) continue;
        bool found = false;
        for (auto name : allowed) if (name == key) found = true;
        if (!found) return false;
    }
    return true;
}

std::string read_direction(const JsonValue* rules, bool up, ScalingDirection& out) {
    out.window_ms = up ? 0 : 300000;
    if (!missing(rules)) {
        if (!has_only(*rules, {"selectPolicy", "stabilizationWindowSeconds", "policies", "tolerance"}))
            return "expected a scaling rule with supported fields";
        if (const auto* s = rules->get("selectPolicy"); !missing(s)) {
            if (s->str_val == "Disabled") out.selection = ScalingDirection::Disabled;
            else if (s->str_val == "Min") out.selection = ScalingDirection::Min;
            else if (s->str_val != "Max") return "selectPolicy must be Max, Min or Disabled";
        }
        if (const auto* v = rules->get("stabilizationWindowSeconds"); !missing(v)) {
            if (!valid_replica_count(*v) || v->num_val > 3600)
                return "stabilizationWindowSeconds must be an integer from 0 to 3600";
            out.window_ms = static_cast<uint32_t>(v->num_val) * 1000;
        }
        if (const auto* v = rules->get("tolerance"); !missing(v)) {
            auto q = milli_quantity(v);
            if (!q.valid || q.fractional || q.value > UINT32_MAX)
                return "tolerance must be non-negative with at most three decimal places";
            out.tolerance_milli = static_cast<uint32_t>(q.value);
        }
        if (const auto* list = rules->get("policies"); !missing(list)) {
            if (!list->is_array() || list->arr_val.empty()) return "policies must be a non-empty array";
            for (const auto& p : list->arr_val) {
                const auto type = p.get_string("type");
                const auto* value = p.get("value");
                const auto* period = p.get("periodSeconds");
                if (!has_only(p, {"type", "value", "periodSeconds"}) || (type != "Pods" && type != "Percent") ||
                    !positive(value) || !positive(period) || period->num_val > 1800)
                    return "policies require Pods or Percent, a positive value and periodSeconds from 1 to 1800";
                out.policies.push_back({type == "Percent", static_cast<int32_t>(value->num_val),
                                        static_cast<uint32_t>(period->num_val) * 1000});
            }
        }
    }
    if (out.policies.empty()) {
        out.policies.push_back({true, 100, 15000});
        if (up) out.policies.push_back({false, 4, 15000});
    }
    return {};
}

std::string read_target(const JsonValue& metric, ResourceTarget& out) {
    const auto* res = metric.get("resource");
    if (!has_only(metric, {"type", "resource"}) || metric.get_string("type") != "Resource" ||
        !res || !has_only(*res, {"name", "target"})) return "expected a Resource metric";
    const auto name = res->get_string("name");
    if (name != "cpu" && name != "memory") return "resource.name must be cpu or memory";
    out.cpu = name == "cpu";
    const auto* target = res->get("target");
    if (!target) return "missing resource.target";
    const auto type = target->get_string("type");
    if (type == "Utilization") {
        const auto* v = target->get("averageUtilization");
        if (!has_only(*target, {"type", "averageUtilization"}) || !positive(v))
            return "averageUtilization must be a positive integer percentage";
        out.target = static_cast<uint64_t>(v->num_val);
    } else if (type == "AverageValue") {
        out.utilization = false;
        const auto* v = target->get("averageValue");
        const auto q = out.cpu ? milli_quantity(v) : quantity(v);
        if (!has_only(*target, {"type", "averageValue"}) || !q.valid || !q.value ||
            (out.cpu && q.fractional) || q.value > UINT32_MAX)
            return "averageValue must be a positive quantity in bytes or whole millicores";
        out.target = q.value;
    } else return "target.type must be Utilization or AverageValue";
    return {};
}

} // namespace

std::string AutoscalerPolicy::target_key(const std::string& ns) const {
    return std::string(kind == "StatefulSet" ? kStatefulSets : "/registry/deployments/") + ns + "/" + name;
}

void default_autoscaler(JsonValue& doc) {
    auto* spec = doc.get_mut("spec");
    if (!spec || !spec->is_object()) return;
    if (missing(spec->get("minReplicas"))) spec->set("minReplicas", {JsonType::Number, false, 1, "", {}, {}});
    auto* ref = spec->get_mut("scaleTargetRef");
    if (ref && ref->is_object() && missing(ref->get("apiVersion")))
        ref->set("apiVersion", {JsonType::String, false, 0, "apps/v1", {}, {}});
    const auto* metrics = spec->get("metrics");
    if (missing(metrics) || (metrics->is_array() && metrics->arr_val.empty())) {
        JsonValue defaults;
        std::string err;
        if (parse_json(R"([{"type":"Resource","resource":{"name":"cpu","target":{"type":"Utilization","averageUtilization":80}}}])",
                       defaults, err)) spec->set("metrics", std::move(defaults));
    }
}

std::string autoscaler_policy(const JsonValue& doc, AutoscalerPolicy& out) {
    out = AutoscalerPolicy{};
    const auto* spec = doc.get("spec");
    if (!spec || !has_only(*spec, {"scaleTargetRef", "minReplicas", "maxReplicas", "metrics", "behavior"}))
        return "spec must be an object with supported autoscaling fields";
    const auto* ref = spec->get("scaleTargetRef");
    if (!ref || !has_only(*ref, {"kind", "name", "apiVersion"}) || ref->get_string("apiVersion") != "apps/v1")
        return "spec.scaleTargetRef must reference apps/v1";
    out.kind = ref->get_string("kind");
    out.name = ref->get_string("name");
    if (out.kind != "Deployment" && out.kind != "StatefulSet")
        return "spec.scaleTargetRef.kind must be Deployment or StatefulSet";
    if (!workload_name(out.name))
        return "spec.scaleTargetRef.name must be a workload name in this namespace";
    if (!positive(spec->get("minReplicas")) || !positive(spec->get("maxReplicas")) ||
        spec->get_int("minReplicas") > spec->get_int("maxReplicas"))
        return "spec requires 1 <= minReplicas <= maxReplicas";
    out.minimum = static_cast<int32_t>(spec->get_int("minReplicas"));
    out.maximum = static_cast<int32_t>(spec->get_int("maxReplicas"));
    const auto* metrics = spec->get("metrics");
    if (!metrics || !metrics->is_array() || metrics->arr_val.empty()) return "spec.metrics must be a non-empty array";
    for (const auto& m : metrics->arr_val) {
        ResourceTarget target;
        if (auto why = read_target(m, target); !why.empty()) return "spec.metrics: " + why;
        for (const auto& other : out.metrics)
            if (other.cpu == target.cpu) return "spec.metrics: specify each resource only once";
        out.metrics.push_back(target);
    }
    const auto* behavior = spec->get("behavior");
    if (!missing(behavior) && !has_only(*behavior, {"scaleUp", "scaleDown"})) return "spec.behavior expects scaleUp or scaleDown";
    if (auto why = read_direction(behavior ? behavior->get("scaleUp") : nullptr, true, out.up); !why.empty())
        return "spec.behavior.scaleUp: " + why;
    if (auto why = read_direction(behavior ? behavior->get("scaleDown") : nullptr, false, out.down); !why.empty())
        return "spec.behavior.scaleDown: " + why;
    return {};
}

} // namespace kube32::models
