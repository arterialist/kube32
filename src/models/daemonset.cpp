#include "models/daemonset.hpp"
#include "models/label_selector.hpp"

namespace kube32::models {

// kubectl rollout status checks the actual type on the wire. A controller
// default alone leaves a DaemonSet without an explicit strategy unreadable.
bool default_daemonset(JsonValue& doc) {
    auto* spec = doc.get_mut("spec");
    if (!spec || !spec->is_object()) return false;
    bool changed = false;
    if (const auto* limit = spec->get("revisionHistoryLimit"); !limit || limit->is_null()) {
        spec->set("revisionHistoryLimit", jnum(10));
        changed = true;
    }
    auto* strategy = spec->get_mut("updateStrategy");
    if (!strategy || strategy->is_null()) {
        JsonValue update(JsonType::Object);
        spec->set("updateStrategy", std::move(update));
        strategy = spec->get_mut("updateStrategy");
    }
    const auto* type = strategy->get("type");
    if (strategy->is_object() && (!type || type->is_null() || (type->is_string() && type->string().empty()))) {
        strategy->set("type", jstr("RollingUpdate"));
        changed = true;
    }
    return changed;
}

std::string daemonset_policy(const JsonValue& doc, DaemonSetPolicy& out, const JsonValue* old) {
    out = DaemonSetPolicy{};
    const auto* spec = doc.get("spec");
    const auto* tmpl = spec ? spec->get("template") : nullptr;
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    const auto* containers = pod ? pod->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->items().empty())
        return "spec.template.spec.containers: at least one container is required";
    for (const auto& c : containers->items()) {
        if (c.get_string("name").empty() || c.get_string("image").empty())
            return "spec.template.spec.containers: each container needs a name and an image";
    }
    if (const auto* policy = pod->get("restartPolicy"); policy && !policy->is_null() &&
        (!policy->is_string() || (!policy->string().empty() && policy->string() != "Always")))
        return "DaemonSet spec.template.spec.restartPolicy must be Always";
    if (const auto* deadline = pod->get("activeDeadlineSeconds"); deadline && !deadline->is_null())
        return "spec.template.spec.activeDeadlineSeconds is not supported for DaemonSets";
    const auto* meta = tmpl->get("metadata");
    if (meta && !meta->is_null() && !meta->is_object()) return "spec.template.metadata: expected an object";
    if (meta && meta->get("deletionTimestamp") && !meta->get("deletionTimestamp")->is_null())
        return "spec.template.metadata.deletionTimestamp: cannot create a terminating Pod";

    if (auto why = workload_selector(*spec, meta, old, kRevisionLabel); !why.empty()) return why;
    if (const auto* limit = spec->get("revisionHistoryLimit"); limit && !limit->is_null()) {
        if (!valid_replica_count(*limit)) return "spec.revisionHistoryLimit: expected a non-negative integer";
        out.history_limit = static_cast<int64_t>(limit->number());
    }

    if (const auto* v = spec->get("minReadySeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.minReadySeconds: expected a non-negative integer";
        out.min_ready_ms = static_cast<uint64_t>(v->number()) * 1000;
    }
    const auto* strategy = spec->get("updateStrategy");
    if (!strategy || strategy->is_null()) return {};
    if (!strategy->is_object()) return "spec.updateStrategy: expected an object";
    if (const auto* type = strategy->get("type"); type && !type->is_null()) {
        if (type->string() != "RollingUpdate" && type->string() != "OnDelete")
            return "spec.updateStrategy.type: expected RollingUpdate or OnDelete";
        out.on_delete = type->string() == "OnDelete";
    }
    const auto* ru = strategy->get("rollingUpdate");
    if (!ru || ru->is_null()) return {};
    if (out.on_delete) return "spec.updateStrategy.rollingUpdate cannot be set with OnDelete";
    if (!ru->is_object()) return "spec.updateStrategy.rollingUpdate: expected an object";
    if (const auto* v = ru->get("maxUnavailable"); v && !v->is_null() && !out.unavailable.parse(*v))
        return "spec.updateStrategy.rollingUpdate.maxUnavailable: expected a non-negative integer or 0% to 100%";
    if (const auto* v = ru->get("maxSurge"); v && !v->is_null() && !out.surge.parse(*v))
        return "spec.updateStrategy.rollingUpdate.maxSurge: expected a non-negative integer or 0% to 100%";
    if ((out.unavailable.value == 0) == (out.surge.value == 0))
        return "spec.updateStrategy.rollingUpdate: exactly one of maxUnavailable and maxSurge must be positive";
    return {};
}

} // namespace kube32::models
