#include "models/finalizers.hpp"
#include "models/job.hpp"
#include "models/label_selector.hpp"

#include <algorithm>

namespace kube32::models {
namespace {

bool qualified_finalizer(std::string_view name) {
    const auto slash = name.find('/');
    if (slash == std::string_view::npos || slash > 253) return false;
    auto domain = name.substr(0, slash);
    for (;;) {
        const auto dot = domain.find('.');
        if (!valid_namespace_name(domain.substr(0, dot))) return false;
        if (dot == std::string_view::npos) break;
        domain.remove_prefix(dot + 1);
    }
    name.remove_prefix(slash + 1);
    constexpr auto chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    constexpr std::string_view punctuation = "._-";
    return !name.empty() && name.size() <= 63 && name.find_first_not_of(chars) == std::string_view::npos &&
           punctuation.find(name.front()) == std::string_view::npos && punctuation.find(name.back()) == std::string_view::npos;
}

bool contains(const JsonValue* list, std::string_view name) {
    if (list) for (const auto& f : list->items()) if (f.string() == name) return true;
    return false;
}

} // namespace

std::string validate_finalizers(const JsonValue* list, const JsonValue* allowed, bool namespace_spec) {
    if (!list || list->is_null()) return {};
    if (!list->is_array()) return "finalizers must be an array";
    for (const auto& f : list->items()) {
        const auto& name = f.string();
        if (!f.is_string() || (!(namespace_spec && name == "kubernetes") && !qualified_finalizer(name)))
            return "expected a qualified finalizer name";
        if (allowed && !contains(allowed, name)) return "cannot add finalizers during deletion";
        for (const auto& prior : list->items()) {
            if (&prior == &f) break;
            if (prior.string() == name) return "duplicate finalizer " + name;
        }
    }
    return {};
}

bool has_finalizers(const JsonValue* metadata, std::string_view except) {
    const auto* list = metadata ? metadata->get("finalizers") : nullptr;
    if (list) for (const auto& f : list->items()) if (f.string() != except) return true;
    return false;
}

bool has_finalizer(const JsonValue* metadata, std::string_view name) {
    return metadata && contains(metadata->get("finalizers"), name);
}

bool release_finalizer(JsonValue& metadata, std::string_view name) {
    auto* list = metadata.get_mut("finalizers");
    if (!list || !list->is_array()) return false;
    auto& entries = list->mutable_items();
    auto it = std::remove_if(entries.begin(), entries.end(), [name](const JsonValue& f) { return f.string() == name; });
    if (it == entries.end()) return false;
    entries.erase(it, entries.end());
    if (entries.empty()) metadata.remove("finalizers");
    return true;
}

bool pod_stopped(const JsonValue& pod) {
    const auto* spec = pod.get("spec");
    const auto* status = pod.get("status");
    const auto* node = spec ? spec->get("nodeName") : nullptr;
    const auto* phase = status ? status->get("phase") : nullptr;
    return !node || node->string().empty() || node->string() == "<none>" ||
           (phase && (phase->string() == "Succeeded" || phase->string() == "Failed"));
}

void mark_pod_stopped(JsonValue& pod, const char* reason) {
    if (pod_stopped(pod)) return;
    auto* meta = pod.get_mut("metadata");
    if (!meta) return;
    // A requested stop of a running task is not a Job result. Leave
    // completed tasks and their tracking finalizers to the Job controller.
    release_finalizer(*meta, kJobTracking);
    mark_deleting(*meta, 0);
    JsonValue status(JsonType::Object);
    status.set("phase", jstr("Failed"));
    status.set("reason", jstr(reason));
    pod.set("status", std::move(status));
}

FinalizerGuard::FinalizerGuard(const JsonValue* before, bool pod)
    : deleting_(deleting(before)), pod_(pod), job_uid_(pod && before ? tracked_job_uid(*before) : std::string_view{}) {
    if (deleting_) {
        timestamp_ = before->get_string("deletionTimestamp");
        grace_ = before->get_int("deletionGracePeriodSeconds", -1);
        if (const auto* list = before->get("finalizers")) allowed_ = *list;
    }
}

std::string FinalizerGuard::validate(const JsonValue* after) const {
    const auto* grace = after ? after->get("deletionGracePeriodSeconds") : nullptr;
    if (deleting_ != deleting(after) || (after && after->get_string("deletionTimestamp") != timestamp_) ||
        (grace && !grace->is_null() ? (!grace->is_number() || grace_ < 0 || grace->number() != grace_) : grace_ >= 0))
        return "deletion fields are owned by the API server";
    if (pod_ && (job_uid_.empty() ? has_finalizer(after, kJobTracking) : (!after || tracked_job_uid(*after) != job_uid_)))
        return "the Job controller owns the result tracking finalizer";
    return validate_finalizers(after ? after->get("finalizers") : nullptr, deleting_ ? &allowed_ : nullptr);
}

bool FinalizerGuard::released(const JsonValue* after) const {
    return deleting_ && !allowed_.items().empty() && !has_finalizers(after);
}

} // namespace kube32::models
