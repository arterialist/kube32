#include "models/statefulset.hpp"
#include "models/daemonset.hpp"
#include "models/finalizers.hpp"
#include "models/label_selector.hpp"
#include "models/volume.hpp"

#include <algorithm>

namespace kube32::models {
namespace {
JsonValue text(const char* s) { return {JsonType::String, false, 0, s, {}, {}}; }
JsonValue number(double n) { return {JsonType::Number, false, n, "", {}, {}}; }

bool missing(const JsonValue* v) { return !v || v->is_null(); }

bool changed(const JsonValue& before, const JsonValue& after, const char* field) {
    const auto* a = before.get(field);
    const auto* b = after.get(field);
    if (missing(a) || missing(b)) return missing(a) != missing(b);
    return !json_equal(*a, *b);
}

std::string claim_policy(const JsonValue& spec, const JsonValue& pod, const std::string& longest,
                         StatefulSetPolicy& out) {
    const auto* claims = spec.get("volumeClaimTemplates");
    if (missing(claims)) return {};
    if (!claims->is_array() || claims->arr_val.size() > 1)
        return "spec.volumeClaimTemplates: the Wasm filesystem supports one claim per Pod";
    if (claims->arr_val.empty()) return {};
    const auto& claim = claims->arr_val.front();
    const auto* meta = claim.get("metadata");
    out.claim = meta ? meta->get_string("name") : "";
    if (!valid_namespace_name(out.claim) || !valid_volume_claim(out.claim + "-" + longest))
        return "spec.volumeClaimTemplates[0].metadata.name: generated claim names must fit in 32 characters";
    if (deleting(meta) || meta->get("ownerReferences") || meta->get("finalizers"))
        return "spec.volumeClaimTemplates[0].metadata: claims must survive scale down and deletion";
    if (const auto* labels = meta->get("labels"); !missing(labels) && !labels->is_object())
        return "spec.volumeClaimTemplates[0].metadata.labels must be an object";
    if (const auto* annotations = meta->get("annotations"); !missing(annotations) && !annotations->is_object())
        return "spec.volumeClaimTemplates[0].metadata.annotations must be an object";
    ClaimSpec request;
    if (auto why = request.parse(claim); !why.empty()) return "spec.volumeClaimTemplates[0]." + why;
    if (claim.get("spec")->get("volumeName"))
        return "spec.volumeClaimTemplates[0].spec.volumeName is assigned by the scheduler";
    PodVolume volume;
    if (auto why = parse_volume(pod, volume, out.claim); !why.empty()) return "spec.template.spec." + why;
    if (!volume.managed()) return "spec.volumeClaimTemplates[0] needs a matching container volumeMount";
    return {};
}
} // namespace

std::vector<std::string> stateful_identity(const JsonValue& pod) {
    const auto* meta = pod.get("metadata");
    const auto* refs = meta ? meta->get("ownerReferences") : nullptr;
    if (!refs) return {};
    for (const auto& ref : refs->arr_val) {
        if (!ref.get_bool("controller") || ref.get_string("kind") != "StatefulSet") continue;
        const auto* labels = meta->get("labels");
        const auto* spec = pod.get("spec");
        return {ref.get_string("apiVersion"), ref.get_string("uid"), ref.get_string("name"),
                labels ? labels->get_string(kRevisionLabel) : "", labels ? labels->get_string(kPodIndex) : "",
                labels ? labels->get_string(kStatefulPodName) : "", spec ? spec->get_string("hostname") : "",
                spec ? spec->get_string("subdomain") : "", spec ? spec->get_string("nodeName") : ""};
    }
    return {};
}

void default_statefulset(JsonValue& doc) {
    auto* spec = doc.get_mut("spec");
    if (!spec || !spec->is_object()) return;
    if (missing(spec->get("replicas"))) spec->set("replicas", number(1));
    if (missing(spec->get("revisionHistoryLimit"))) spec->set("revisionHistoryLimit", number(10));
    auto* policy = spec->get("podManagementPolicy");
    if (missing(policy) || (policy->is_string() && policy->str_val.empty()))
        spec->set("podManagementPolicy", text("OrderedReady"));
    if (missing(spec->get("updateStrategy"))) {
        JsonValue v;
        v.type = JsonType::Object;
        spec->set("updateStrategy", std::move(v));
    }
    auto* update = spec->get_mut("updateStrategy");
    const auto* type = update->get("type");
    if (update->is_object() && (missing(type) || (type->is_string() && type->str_val.empty())))
        update->set("type", text("RollingUpdate"));
}

std::string statefulset_policy(const JsonValue& doc, StatefulSetPolicy& out, const JsonValue* previous) {
    out = {};
    const auto* meta = doc.get("metadata");
    const auto name = meta ? meta->get_string("name") : "";
    if (!valid_namespace_name(name)) return "metadata.name must be a DNS label";
    const auto* spec = doc.get("spec");
    if (!spec || !spec->is_object()) return "spec must be an object";
    out.service = spec->get_string("serviceName");
    if (!valid_namespace_name(out.service)) return "spec.serviceName must name a governing Service";
    if (const auto* old = previous ? previous->get("spec") : nullptr) {
        for (const char* field : {"serviceName", "podManagementPolicy", "volumeClaimTemplates"}) {
            if (changed(*old, *spec, field)) return std::string("spec.") + field + " is immutable";
        }
    }
    for (const auto* field : {"replicas", "revisionHistoryLimit", "minReadySeconds"}) {
        const auto* v = spec->get(field);
        if (!missing(v) && !valid_replica_count(*v))
            return std::string("spec.") + field + " must be a non-negative integer";
    }
    out.replicas = spec->get_int("replicas", 1);
    out.history_limit = spec->get_int("revisionHistoryLimit", 10);
    out.min_ready_ms = static_cast<uint64_t>(spec->get_int("minReadySeconds")) * 1000;
    if (auto* ordinals = spec->get("ordinals"); !missing(ordinals)) {
        auto* start = ordinals->get("start");
        if (!ordinals->is_object() || (!missing(start) && !valid_replica_count(*start)))
            return "spec.ordinals.start must be a non-negative integer";
        out.start = ordinals->get_int("start");
    }
    const auto last = out.start + std::max<int64_t>(1, out.replicas) - 1;
    if (last > INT32_MAX) return "spec.ordinals.start and spec.replicas exceed the supported index range";
    const auto longest = name + "-" + std::to_string(last);
    if (longest.size() > 63) return "metadata.name: generated Pod hostnames must fit in 63 characters";
    const auto* tmpl = spec->get("template");
    const auto* tm = tmpl ? tmpl->get("metadata") : nullptr;
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    const auto* containers = pod ? pod->get("containers") : nullptr;
    if (!containers || !containers->is_array() || containers->arr_val.empty())
        return "spec.template.spec.containers: at least one container is required";
    if (!tm || !tm->is_object() || deleting(tm))
        return "spec.template.metadata must be an object without deletion fields";
    for (const auto& c : containers->arr_val)
        if (c.get_string("name").empty() || c.get_string("image").empty())
            return "spec.template.spec.containers: each container needs a name and an image";
    if (!pod->get_string("nodeName").empty()) return "spec.template.spec.nodeName: use nodeSelector for placement";
    if (const auto* restart = pod->get("restartPolicy"); !missing(restart) &&
        (!restart->is_string() || (!restart->str_val.empty() && restart->str_val != "Always")))
        return "spec.template.spec.restartPolicy must be Always";
    if (!missing(pod->get("activeDeadlineSeconds")))
        return "spec.template.spec.activeDeadlineSeconds is unsupported for StatefulSets";
    auto* selector = spec->get("selector");
    if (!selector) return "spec.selector is required";
    if (auto why = workload_selector(*spec, tm, previous, kRevisionLabel); !why.empty()) return why;
    if (selector_has_key(*selector, kStatefulPodName) || selector_has_key(*selector, kPodIndex))
        return "spec.selector cannot select the ordinal or Pod name";
    const auto policy = spec->get_string("podManagementPolicy");
    if (policy != "OrderedReady" && policy != "Parallel")
        return "spec.podManagementPolicy must be OrderedReady or Parallel";
    out.parallel = policy == "Parallel";
    if (const auto* strategy = spec->get("updateStrategy"); !missing(strategy)) {
        const auto type = strategy->get_string("type");
        if (!strategy->is_object() || (type != "RollingUpdate" && type != "OnDelete"))
            return "spec.updateStrategy.type must be RollingUpdate or OnDelete";
        out.on_delete = type == "OnDelete";
        if (const auto* rolling = strategy->get("rollingUpdate"); !missing(rolling)) {
            if (out.on_delete || !rolling->is_object()) return "spec.updateStrategy.rollingUpdate requires RollingUpdate";
            if (const auto* v = rolling->get("partition"); !missing(v)) {
                if (!valid_replica_count(*v)) return "spec.updateStrategy.rollingUpdate.partition must be a non-negative integer";
                out.partition = rolling->get_int("partition");
            }
            if (const auto* v = rolling->get("maxUnavailable"); !missing(v)) {
                if (!out.unavailable.parse(*v) || !out.unavailable.value)
                    return "spec.updateStrategy.rollingUpdate.maxUnavailable must be positive";
            }
        }
    }
    if (const auto* p = spec->get("persistentVolumeClaimRetentionPolicy"); !missing(p)) {
        if (!p->is_object()) return "spec.persistentVolumeClaimRetentionPolicy must be an object";
        for (auto* key : {"whenDeleted", "whenScaled"}) {
            auto* v = p->get(key);
            if (!missing(v) && (!v->is_string() || (!v->str_val.empty() && v->str_val != "Retain")))
                return "spec.persistentVolumeClaimRetentionPolicy: local claims only support Retain";
        }
    }
    return claim_policy(*spec, *pod, longest, out);
}

} // namespace kube32::models
