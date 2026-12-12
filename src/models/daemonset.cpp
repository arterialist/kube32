#include "models/daemonset.hpp"
#include "models/label_selector.hpp"

namespace kube32::models {

std::string daemonset_policy(const JsonValue& doc, DaemonSetPolicy& out, const JsonValue* old) {
    out = DaemonSetPolicy{};
    const auto* spec = doc.get("spec");
    const auto* tmpl = spec ? spec->get("template") : nullptr;
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    const auto* containers = pod ? pod->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->arr_val.empty())
        return "spec.template.spec.containers: at least one container is required";
    for (const auto& c : containers->arr_val) {
        if (c.get_string("name").empty() || c.get_string("image").empty())
            return "spec.template.spec.containers: each container needs a name and an image";
    }
    if (const auto* policy = pod->get("restartPolicy"); policy && !policy->is_null() &&
        (!policy->is_string() || (!policy->str_val.empty() && policy->str_val != "Always")))
        return "DaemonSet spec.template.spec.restartPolicy must be Always";
    if (const auto* deadline = pod->get("activeDeadlineSeconds"); deadline && !deadline->is_null())
        return "spec.template.spec.activeDeadlineSeconds is not supported for DaemonSets";
    const auto* meta = tmpl->get("metadata");
    if (meta && !meta->is_null() && !meta->is_object()) return "spec.template.metadata: expected an object";
    if (meta && meta->get("deletionTimestamp") && !meta->get("deletionTimestamp")->is_null())
        return "spec.template.metadata.deletionTimestamp: cannot create a terminating Pod";

    // Older kube32 manifests omit the selector and use owner references
    // only. When supplied, the selector is part of the controller identity.
    const auto* selector = spec->get("selector");
    const auto* before = old ? old->get("spec") : nullptr;
    const auto* prior = before ? before->get("selector") : nullptr;
    if (prior && (!selector || !json_equal(*prior, *selector))) return "spec.selector is immutable";
    if (selector) {
        std::string error;
        if (!validate_label_selector(selector, "spec.selector", error)) return error;
        const auto* labels = selector->get("matchLabels");
        const auto* expressions = selector->get("matchExpressions");
        if ((!labels || labels->obj_val.empty()) && (!expressions || expressions->arr_val.empty()))
            return "spec.selector may not be empty";
        if (selector_has_key(*selector, "controller-revision-hash"))
            return "spec.selector cannot select the controller's revision label";
        if (!matches_labels(selector, meta ? meta->get("labels") : nullptr))
            return "spec.selector must match spec.template.metadata.labels";
    }

    if (const auto* v = spec->get("minReadySeconds"); v && !v->is_null()) {
        if (!valid_replica_count(*v)) return "spec.minReadySeconds: expected a non-negative integer";
        out.min_ready_ms = static_cast<uint64_t>(v->num_val) * 1000;
    }
    const auto* strategy = spec->get("updateStrategy");
    if (!strategy || strategy->is_null()) return {};
    if (!strategy->is_object()) return "spec.updateStrategy: expected an object";
    if (const auto* type = strategy->get("type"); type && !type->is_null()) {
        if (type->str_val != "RollingUpdate" && type->str_val != "OnDelete")
            return "spec.updateStrategy.type: expected RollingUpdate or OnDelete";
        out.on_delete = type->str_val == "OnDelete";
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
