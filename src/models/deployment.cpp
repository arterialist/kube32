#include "models/deployment.hpp"

#include <algorithm>

namespace kube32::models {

namespace {

// The zero check applies before rounding: a positive percentage can round
// down to zero for a small deployment with no surge capacity.
bool budget(const JsonValue* v, int64_t desired, bool surge, int64_t& count, bool& zero) {
    AvailabilityTarget target{25, true};
    if (v && !v->is_null() && !target.parse(*v, surge ? INT32_MAX : 100)) return false;
    zero = target.value == 0;
    count = target.count(desired, surge);
    return true;
}

} // namespace

const JsonValue* deployment_owner(const JsonValue& meta) {
    const auto* refs = meta.get("ownerReferences");
    if (!refs) return nullptr;
    bool replica_set = false;
    const JsonValue* deployment = nullptr;
    for (const auto& ref : refs->items()) {
        if (ref.get_string("apiVersion") != "apps/v1") continue;
        if (ref.get_string("kind") == "Deployment") {
            if (ref.get_bool("controller")) return &ref;
            deployment = &ref;
        } else if (ref.get_bool("controller") && ref.get_string("kind") == "ReplicaSet") {
            replica_set = true;
        }
    }
    return replica_set ? deployment : nullptr;
}

std::string deployment_policy(const JsonValue& doc, DeploymentPolicy& out) {
    out = DeploymentPolicy{};
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return "spec: expected an object";
    const auto* tmpl = spec->get("template");
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    const auto* containers = pod ? pod->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->items().empty())
        return "spec.template.spec.containers: at least one container is required";
    for (const auto& c : containers->items()) {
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
        out.replicas = static_cast<int64_t>(v->number());
    }
    if (const auto* v = spec->get("revisionHistoryLimit"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.revisionHistoryLimit: expected a non-negative integer";
        out.history_limit = static_cast<int64_t>(v->number());
    }
    if (const auto* v = spec->get("paused"); v && !v->is_null()) {
        if (!v->is_bool()) return "spec.paused: expected a boolean";
        out.paused = v->boolean();
    }
    if (const auto* v = spec->get("minReadySeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.minReadySeconds: expected a non-negative integer";
        out.min_ready_ms = static_cast<uint64_t>(v->number()) * 1000;
    }
    if (const auto* v = spec->get("progressDeadlineSeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.progressDeadlineSeconds: expected a positive integer";
        out.deadline_ms = static_cast<uint64_t>(v->number()) * 1000;
    }
    if (out.deadline_ms <= out.min_ready_ms) return "spec.progressDeadlineSeconds: must exceed minReadySeconds";

    const auto* strategy = spec->get("strategy");
    if (strategy && !strategy->is_null() && !strategy->is_object()) return "spec.strategy: expected an object";
    const auto* type = strategy ? strategy->get("type") : nullptr;
    const auto* ru = strategy ? strategy->get("rollingUpdate") : nullptr;
    if (type && !type->is_null()) {
        if (!type->is_string() || (type->string() != "RollingUpdate" && type->string() != "Recreate"))
            return "spec.strategy.type: expected RollingUpdate or Recreate";
        out.recreate = type->string() == "Recreate";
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
