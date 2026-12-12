#include "models/deployment.hpp"

#include <algorithm>

namespace kube32::models {

bool valid_replica_count(const JsonValue& v) {
    return v.is_number() && v.num_val >= 0 && v.num_val <= INT32_MAX && v.num_val == static_cast<int64_t>(v.num_val);
}

namespace {

// The zero check applies before rounding: a positive percentage can round
// down to zero for a small deployment with no surge capacity.
bool budget(const JsonValue* v, int64_t desired, bool surge, int64_t& count, bool& zero) {
    int64_t percent = 25;
    zero = false;
    if (v && !v->is_null()) {
        if (valid_replica_count(*v)) {
            count = static_cast<int64_t>(v->num_val);
            zero = count == 0;
            return true;
        }
        if (!v->is_string() || v->str_val.size() < 2 || v->str_val.back() != '%') return false;
        percent = 0;
        for (size_t i = 0; i + 1 < v->str_val.size(); ++i) {
            char c = v->str_val[i];
            if (c < '0' || c > '9') return false;
            percent = percent * 10 + (c - '0');
            if (percent > INT32_MAX || (!surge && percent > 100)) return false;
        }
        zero = percent == 0;
    }
    count = (desired * percent + (surge ? 99 : 0)) / 100;
    return true;
}

} // namespace

std::string deployment_policy(const JsonValue& doc, DeploymentPolicy& out) {
    out = DeploymentPolicy{};
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return "spec: expected an object";
    const auto* tmpl = spec->get("template");
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    const auto* containers = pod ? pod->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->arr_val.empty())
        return "spec.template.spec.containers: at least one container is required";
    for (const auto& c : containers->arr_val) {
        if (c.get_string("name", "").empty() || c.get_string("image", "").empty())
            return "spec.template.spec.containers: each container needs a name and an image";
    }
    if (const auto* m = tmpl->get("metadata")) {
        if (!m->is_object() && !m->is_null()) return "spec.template.metadata: expected an object";
        if (m->get("deletionTimestamp") && !m->get("deletionTimestamp")->is_null())
            return "spec.template.metadata.deletionTimestamp: cannot create a terminating pod";
    }
    if (const auto* v = spec->get("replicas"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.replicas: expected a non-negative integer";
        out.replicas = static_cast<int64_t>(v->num_val);
    }
    if (const auto* v = spec->get("paused"); v && !v->is_null()) {
        if (!v->is_bool()) return "spec.paused: expected a boolean";
        out.paused = v->bool_val;
    }
    if (const auto* v = spec->get("minReadySeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.minReadySeconds: expected a non-negative integer";
        out.min_ready_ms = static_cast<uint64_t>(v->num_val) * 1000;
    }
    if (const auto* v = spec->get("progressDeadlineSeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.progressDeadlineSeconds: expected a positive integer";
        out.deadline_ms = static_cast<uint64_t>(v->num_val) * 1000;
    }
    if (out.deadline_ms <= out.min_ready_ms) return "spec.progressDeadlineSeconds: must exceed minReadySeconds";

    const auto* strategy = spec->get("strategy");
    if (strategy && !strategy->is_null() && !strategy->is_object()) return "spec.strategy: expected an object";
    const auto* type = strategy ? strategy->get("type") : nullptr;
    const auto* ru = strategy ? strategy->get("rollingUpdate") : nullptr;
    if (type && !type->is_null()) {
        if (!type->is_string() || (type->str_val != "RollingUpdate" && type->str_val != "Recreate"))
            return "spec.strategy.type: expected RollingUpdate or Recreate";
        out.recreate = type->str_val == "Recreate";
    }
    if (ru && !ru->is_null()) {
        if (out.recreate) return "spec.strategy.rollingUpdate: cannot be set with Recreate";
        if (!ru->is_object()) return "spec.strategy.rollingUpdate: expected an object";
    }
    if (out.recreate) return {};
    bool zero_surge, zero_unavailable;
    if (!budget(ru ? ru->get("maxSurge") : nullptr, out.replicas, true, out.surge, zero_surge))
        return "spec.strategy.rollingUpdate.maxSurge: expected a non-negative integer or percentage";
    if (!budget(ru ? ru->get("maxUnavailable") : nullptr, out.replicas, false, out.unavailable, zero_unavailable))
        return "spec.strategy.rollingUpdate.maxUnavailable: expected a non-negative integer or 0% to 100%";
    if (zero_surge && zero_unavailable) return "spec.strategy.rollingUpdate: maxSurge and maxUnavailable cannot both be zero";
    if (!out.surge && !out.unavailable) out.unavailable = 1;
    out.unavailable = std::min(out.replicas, out.unavailable);
    return {};
}

} // namespace kube32::models
