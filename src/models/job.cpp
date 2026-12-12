#include "models/job.hpp"
#include "models/availability.hpp"

namespace kube32::models {
namespace {

constexpr char kRetries[] = "kube32.io/job-index-retries";

// Changing the order of fields in a manifest does not change its template.
bool same(const JsonValue& a, const JsonValue& b) {
    if (a.type != b.type) return false;
    if (a.is_object()) {
        if (a.obj_val.size() != b.obj_val.size()) return false;
        for (const auto& field : a.obj_val) {
            const auto* value = b.get(field.first);
            if (!value || !same(field.second, *value)) return false;
        }
        return true;
    }
    if (a.is_array()) {
        if (a.arr_val.size() != b.arr_val.size()) return false;
        for (size_t i = 0; i < a.arr_val.size(); ++i)
            if (!same(a.arr_val[i], b.arr_val[i])) return false;
        return true;
    }
    return a.str_val == b.str_val && a.num_val == b.num_val && a.bool_val == b.bool_val;
}

JsonValue text(const std::string& s) { return {JsonType::String, false, 0, s, {}, {}}; }
JsonValue object() { JsonValue o; o.type = JsonType::Object; return o; }

// The selector lets standard clients such as kubectl logs job/name find
// only this incarnation's Pods, even during deletion and recreation.
std::string set_identity(JsonValue& spec, const std::string& name, const std::string& uid) {
    JsonValue labels = object(), selector = object();
    labels.set("batch.kubernetes.io/controller-uid", text(uid));
    selector.set("matchLabels", std::move(labels));
    if (const auto* given = spec.get("selector"); given && !same(*given, selector))
        return "spec.selector is generated from the Job UID";
    spec.set("selector", std::move(selector));
    auto* tmpl = spec.get_mut("template");
    if (!tmpl->get("metadata")) tmpl->set("metadata", object());
    auto* meta = tmpl->get_mut("metadata");
    if (!meta->is_object()) return "spec.template.metadata must be an object";
    if (!meta->get("labels")) meta->set("labels", object());
    auto* dst = meta->get_mut("labels");
    if (!dst->is_object()) return "spec.template.metadata.labels must be an object";
    for (const auto* prefix : {"batch.kubernetes.io/", ""}) {
        for (const auto& field : {std::pair{"controller-uid", &uid}, std::pair{"job-name", &name}}) {
            const auto key = std::string(prefix) + field.first;
            if (dst->get(key) && dst->get_string(key) != *field.second)
                return "spec.template.metadata.labels conflicts with generated " + key;
            dst->set(key, text(*field.second));
        }
    }
    return {};
}

} // namespace

std::string job_retries(const JsonValue& job) {
    const auto* meta = job.get("metadata");
    const auto* a = meta ? meta->get("annotations") : nullptr;
    return a ? a->get_string(kRetries) : "";
}

bool set_job_retries(JsonValue& job, const std::string& encoded) {
    auto* meta = job.get_mut("metadata");
    if (!meta) return false;
    auto* a = meta->get_mut("annotations");
    if (encoded.empty()) {
        if (!a || !a->get(kRetries)) return false;
        a->remove(kRetries);
        if (a->obj_val.empty()) meta->remove("annotations");
    } else {
        if (a && a->get_string(kRetries) == encoded) return false;
        if (!a || !a->is_object()) {
            meta->set("annotations", object());
            a = meta->get_mut("annotations");
        }
        a->set(kRetries, text(encoded));
    }
    return true;
}

bool job_tracking(const JsonValue& metadata) {
    const auto* finalizers = metadata.get("finalizers");
    const auto* refs = metadata.get("ownerReferences");
    if (!finalizers || !refs) return false;
    for (const auto& f : finalizers->arr_val) {
        if (!f.is_string() || f.str_val != kJobTracking) continue;
        for (const auto& r : refs->arr_val)
            if (r.get_bool("controller") && r.get_string("kind") == "Job" && !r.get_string("uid").empty()) return true;
    }
    return false;
}

std::string job_policy(const JsonValue& doc, JobPolicy& out) {
    out = JobPolicy{};
    const auto* spec = doc.get("spec");
    const auto* tmpl = spec ? spec->get("template") : nullptr;
    const auto* pod = tmpl ? tmpl->get("spec") : nullptr;
    if (!pod || !pod->is_object()) return "spec.template.spec is required";
    const auto policy = pod->get_string("restartPolicy");
    out.on_failure = policy == "OnFailure";
    if (!out.on_failure && policy != "Never")
        return "spec.template.spec.restartPolicy must be Never or OnFailure";
    const auto* containers = pod->get("containers");
    if (!containers || !containers->is_array() || containers->arr_val.empty())
        return "spec.template.spec.containers is required";
    for (const auto& c : containers->arr_val) {
        if (!c.is_object() || c.get_string("name").empty() || c.get_string("image").empty())
            return "spec.template.spec.containers requires a name and image for each container";
        if (const auto* env = c.get("env"); env && !env->is_array()) return "spec.template.spec.containers.env must be an array";
    }
    for (const auto* key : {"parallelism", "completions", "backoffLimit", "backoffLimitPerIndex",
                            "maxFailedIndexes", "ttlSecondsAfterFinished"}) {
        if (const auto* v = spec->get(key); v && !valid_replica_count(*v))
            return std::string("spec.") + key + " must be a non-negative int32";
    }
    if (const auto* v = spec->get("activeDeadlineSeconds")) {
        const int64_t seconds = spec->get_int("activeDeadlineSeconds");
        if (seconds < 1 || seconds > 9007199254740991LL || v->num_val != static_cast<double>(seconds))
            return "spec.activeDeadlineSeconds must be a positive integer";
        out.deadline_ms = static_cast<uint64_t>(seconds) * 1000;
    }
    if (const auto* v = spec->get("suspend"); v && !v->is_bool()) return "spec.suspend must be a boolean";
    out.suspended = spec->get_bool("suspend");
    const auto mode = spec->get_string("completionMode");
    out.indexed = mode == "Indexed";
    if (spec->get("completionMode") && !out.indexed && mode != "NonIndexed") return "spec.completionMode must be Indexed or NonIndexed";
    out.parallelism = spec->get_int("parallelism", 1);
    out.completions = spec->get_int("completions", spec->get("parallelism") ? -1 : 1);
    if (out.indexed && (!spec->get("completions") || out.parallelism > 100000))
        return "Indexed Jobs require spec.completions and spec.parallelism at most 100000";
    out.backoff_per_index = spec->get_int("backoffLimitPerIndex", -1);
    out.max_failed_indexes = spec->get_int("maxFailedIndexes", -1);
    if (out.backoff_per_index >= 0 && (!out.indexed || out.on_failure))
        return "spec.backoffLimitPerIndex requires an Indexed Job with restartPolicy Never";
    if (out.max_failed_indexes >= 0 && (out.backoff_per_index < 0 || out.max_failed_indexes > out.completions))
        return "spec.maxFailedIndexes requires spec.backoffLimitPerIndex and cannot exceed spec.completions";
    out.backoff_limit = spec->get_int("backoffLimit", out.backoff_per_index >= 0 ? INT32_MAX : 6);
    out.ttl_seconds = spec->get_int("ttlSecondsAfterFinished", -1);
    // Never run a task with weaker completion or ownership semantics.
    for (const auto* key : {"podFailurePolicy", "successPolicy", "scheduling"})
        if (spec->get(key)) return std::string("spec.") + key + " is not supported";
    if (const auto* v = spec->get("manualSelector"); v && (!v->is_bool() || v->bool_val)) return "spec.manualSelector must be false";
    if (spec->get("managedBy") && spec->get_string("managedBy") != "kubernetes.io/job-controller")
        return "spec.managedBy requires the built-in Job controller";
    if (spec->get("podReplacementPolicy") && spec->get_string("podReplacementPolicy") != "Failed")
        return "only spec.podReplacementPolicy Failed is supported";
    return {};
}

std::string prepare_job(JsonValue& doc, const JsonValue* old) {
    JobPolicy policy;
    if (auto why = job_policy(doc, policy); !why.empty()) return why;
    const auto* meta = doc.get("metadata");
    const auto uid = meta ? meta->get_string("uid") : "";
    const auto name = meta ? meta->get_string("name") : "";
    if (uid.empty() || name.empty() || name.size() > 63) return "Job requires a name up to 63 characters and a UID";
    if (const auto* a = meta->get("annotations"); a && !a->is_object()) return "metadata.annotations must be an object";
    set_job_retries(doc, old ? job_retries(*old) : "");
    auto* spec = doc.get_mut("spec");
    // Preserve the distinction if parallelism alone is patched later.
    if (!spec->get("parallelism") && !spec->get("completions"))
        spec->set("completions", JsonValue{JsonType::Number, false, 1, "", {}, {}});
    if (auto why = set_identity(*spec, name, uid); !why.empty()) return why;
    if (!old) return {};
    const auto* before = old->get("spec");
    if (!before || !before->get("template")) return "stored Job has no template";
    if (before->get_string("completionMode", "NonIndexed") != spec->get_string("completionMode", "NonIndexed"))
        return "spec.completionMode is immutable";
    if (before->get_int("backoffLimitPerIndex", -1) != policy.backoff_per_index)
        return "spec.backoffLimitPerIndex is immutable";
    const int64_t was = before->get_int("completions", before->get("parallelism") ? -1 : 1);
    if (was != policy.completions && (!policy.indexed || was != before->get_int("parallelism", 1) || policy.completions != policy.parallelism))
        return "spec.completions is immutable except when scaling an Indexed Job together with spec.parallelism";
    if (before->get("selector")) {
        if (!same(*before->get("template"), *spec->get("template"))) return "spec.template is immutable";
    } else {
        // Jobs stored by older releases lack the generated labels.
        auto prior = *before;
        if (!set_identity(prior, name, uid).empty() || !same(*prior.get("template"), *spec->get("template")))
            return "spec.template is immutable";
    }
    return {};
}

} // namespace kube32::models
