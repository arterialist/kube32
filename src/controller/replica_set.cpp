#include "controller/deployment_controller.hpp"
#include "models/deployment.hpp"
#include "models/finalizers.hpp"
#include "models/label_selector.hpp"

#include <algorithm>

namespace kube32::controller {
namespace {

using models::JsonType;
using models::JsonValue;
using models::jnum;
using models::jstr;
using storage::Status;

bool fully_labeled(const JsonValue& labels, const JsonValue* tmpl) {
    if (!tmpl) return true;
    for (const auto& [key, value] : tmpl->members()) {
        const auto* actual = labels.get(key);
        if (!actual || !actual->is_string() || actual->string() != value.string()) return false;
    }
    return true;
}

void failure_condition(JsonValue& status, const JsonValue* prior, const std::string& reason, const std::string& message) {
    JsonValue condition(JsonType::Object), conditions(JsonType::Array);
    condition.set("type", jstr("ReplicaFailure"));
    condition.set("status", jstr("True"));
    condition.set("reason", jstr(reason));
    condition.set("message", jstr(message));
    auto when = models::now_rfc3339();
    if (const auto* old = prior ? prior->get("conditions") : nullptr) {
        for (const auto& c : old->items()) {
            if (c.get_string("type") == "ReplicaFailure" && c.get_string("status") == "True")
                when = c.get_string("lastTransitionTime", when);
        }
    }
    if (!when.empty()) condition.set("lastTransitionTime", jstr(when));
    conditions.mutable_items().push_back(std::move(condition));
    status.set("conditions", std::move(conditions));
}

} // namespace

// A Pod may be independently labeled, deleted or claimed after the scan.
// Change only the controlling link, conditional on the exact version read.
// Keep the snapshot current so two overlapping sets cannot claim it in one pass.
Status DeploymentController::change_owner(SetPod& pod, const std::string& name, const std::string& uid, bool adopt) {
    std::string raw, error;
    uint64_t version = 0;
    auto read = store_.get_extended(pod.key, raw, &version);
    if (!read.ok()) return read;
    if (!version || version != pod.version) return Status::VersionConflict();
    JsonValue doc;
    if (!models::parse_json(raw, doc, error) || !doc.get("metadata")) return Status::InternalError("Cannot parse Pod");
    std::string().swap(raw);
    auto* meta = doc.get_mut("metadata");
    if (adopt && models::deleting(meta)) return Status::VersionConflict();
    auto* refs = meta->get_mut("ownerReferences");
    if (!refs) {
        if (!adopt) return Status::VersionConflict();
        meta->set("ownerReferences", JsonValue(JsonType::Array));
        refs = meta->get_mut("ownerReferences");
    }
    if (!refs->is_array()) return Status::InvalidArgument("Expected an ownerReferences array");
    auto& list = refs->mutable_items();
    for (const auto& ref : list) {
        if (ref.get_bool("controller") && (adopt || ref.get_string("uid") != uid)) return Status::VersionConflict();
    }
    list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& ref) {
        return ref.get_string("uid") == uid;
    }), list.end());
    if (adopt) list.push_back(set_reference(name, uid));
    if (list.empty()) meta->remove("ownerReferences");
    uint64_t written = 0;
    auto result = store_.put_extended(pod.key, doc.to_string(), true, true, version, &written);
    if (result.ok()) {
        pod.owner_uid = adopt ? uid : "";
        pod.version = written;
    }
    return result;
}

void DeploymentController::finalize_set(const std::string& key, uint64_t version, JsonValue& set,
                                       std::vector<SetPod>& pods, uint64_t now_ms) {
    auto* meta = set.get_mut("metadata");
    const bool orphan = models::has_finalizer(meta, models::kOrphanReplicas);
    if (!orphan && !models::has_finalizer(meta, models::kDeleteReplicas)) return;
    const auto name = meta->get_string("name");
    const auto ns = meta->get_string("namespace", "default");
    const auto uid = meta->get_string("uid");
    bool pending = false;
    size_t changes = 0;
    for (auto& p : pods) {
        if (p.ns != ns || p.owner_uid != uid) continue;
        if (changes >= cfg_.max_changes_per_deployment) { pending = true; break; }
        if (orphan) {
            if (!change_owner(p, name, uid, false).ok()) pending = true;
        } else {
            // A foreground deletion waits for the child to disappear,
            // including a child's own finalizers and kubelet stop ack.
            pending = true;
            if (p.terminating) continue;
            bool stopping = false;
            delete_pod(p, stopping);
        }
        ++changes;
    }
    if (!pending) {
        models::release_finalizer(*meta, orphan ? models::kOrphanReplicas : models::kDeleteReplicas);
        auto result = models::has_finalizers(meta) ? store_.put_extended(key, set.to_string(), true, true, version)
                                                  : store_.remove(key, version);
        if (result.ok()) return;
    }
    trigger_.wake_at(now_ms + 1000);
}

void DeploymentController::reconcile_set(const std::string& key, uint64_t version, JsonValue& set,
                                          std::vector<SetPod>& pods, uint64_t now_ms) {
    if (!models::validate_replica_set(set).empty()) return;
    const auto& meta = *set.get("metadata");
    const auto& spec = *set.get("spec");
    const auto& tmpl = *spec.get("template");
    const auto* selector = spec.get("selector");
    const auto* labels = tmpl.get("metadata") ? tmpl.get("metadata")->get("labels") : nullptr;
    const auto ns = meta.get_string("namespace", "default");
    const auto name = meta.get_string("name");
    const auto uid = meta.get_string("uid");
    const auto generation = meta.get_int("generation", 1);
    const auto desired = spec.get_int("replicas", 1);
    const auto min_ready = static_cast<uint64_t>(spec.get_int("minReadySeconds")) * 1000;
    const auto limit = cfg_.max_changes_per_deployment;
    auto event = [&](const std::string& reason, const std::string& message, bool warning = false) {
        api::EventSpec ev;
        ev.involved = {"ReplicaSet", name, ns, uid, "apps/v1"};
        ev.component = "replicaset-controller";
        ev.reason = reason;
        ev.message = message;
        ev.warning = warning;
        events_.record(ev);
    };

    size_t changes = 0;
    std::string failed, why;
    bool pending_claims = false;
    int64_t active = 0, ready = 0, available = 0, labeled = 0, terminating = 0, finished = 0;
    std::vector<SetPod*> owned;
    for (auto& pod : pods) {
        if (pod.ns != ns || (!pod.owner_uid.empty() && pod.owner_uid != uid)) continue;
        const bool ours = pod.owner_uid == uid;
        if (pod.terminating) {
            if (ours && !pod.terminal) ++terminating;
            continue;
        }
        const bool matches = models::matches_labels(selector, &pod.labels);
        if (!ours && (!matches || pod.terminal)) continue;
        if (ours != matches && !pod.terminal) {
            if (changes >= limit || !failed.empty()) { pending_claims = true; continue; }
            auto result = change_owner(pod, name, uid, matches);
            if (!result.ok()) {
                failed = matches ? "FailedAdopt" : "FailedRelease";
                why = result.message;
                continue;
            }
            ++changes;
            if (!matches) continue;
        }
        owned.push_back(&pod);
        if (pod.terminal) { ++finished; continue; }
        ++active;
        pod.fully_labeled = fully_labeled(pod.labels, labels);
        if (pod.fully_labeled) ++labeled;
        if (!pod.ready) continue;
        ++ready;
        pod.available = availability_.available(pod.ready_id, now_ms, min_ready, trigger_);
        if (pod.available) ++available;
    }

    // Bound repeated failures like Deployment failures. A template change
    // affects only future replacements, never restarts healthy replicas.
    auto& progress = progress_[uid];
    if (progress.generation != generation) {
        progress = Progress{};
        progress.generation = generation;
    }
    const auto deferred = retry_finished(progress, finished, desired - active, now_ms);
    auto remaining = finished;
    if (active > desired || finished > deferred) {
        std::map<uint64_t, size_t> population;
        for (const auto* p : owned) population[p->board] += !p->terminal;
        // Recompute the preference after each removal. Otherwise a single
        // large scale-down could empty one board and strand all survivors.
        while (changes < limit && failed.empty() && (remaining > deferred || active > desired)) {
            auto next = std::min_element(owned.begin(), owned.end(), [&](const auto* a, const auto* b) {
                return a->remove_before(*b, population[a->board], population[b->board]);
            });
            if (next == owned.end()) break;
            const auto& p = **next;
            bool draining = false;
            auto result = delete_pod(p, draining);
            if (!result.ok()) {
                failed = "FailedDelete";
                why = result.message;
                break;
            }
            ++changes;
            if (p.terminal) --remaining;
            else {
                --population[p.board];
                --active;
                if (p.ready) --ready;
                if (p.available) --available;
                if (p.fully_labeled) --labeled;
                if (draining) ++terminating;
            }
            event("SuccessfulDelete", "Deleted pod " + p.key.substr(p.key.rfind('/') + 1));
            owned.erase(next);
        }
    }
    // As on a Deployment, the board's pins and memory remain occupied
    // while a kubelet is stopping the previous Pod.
    while (changes < limit && failed.empty() && !pending_claims && active + terminating + deferred < desired) {
        std::string pod_name;
        auto result = create_pod(tmpl, ns, name, {}, {}, uid, pod_name);
        if (!result.ok()) {
            failed = "FailedCreate";
            why = result.message;
            break;
        }
        ++changes;
        ++active;
        ++labeled;
        event("SuccessfulCreate", "Created pod " + pod_name);
    }
    if (pending_claims || changes >= limit) trigger_.wake_at(now_ms + cfg_.reconcile_interval_ms);
    const auto* prior = set.get("status");
    JsonValue status(JsonType::Object);
    status.set("observedGeneration", jnum(generation));
    status.set("replicas", jnum(active));
    status.set("fullyLabeledReplicas", jnum(labeled));
    status.set("readyReplicas", jnum(ready));
    status.set("availableReplicas", jnum(available));
    if (terminating) status.set("terminatingReplicas", jnum(terminating));
    if (!failed.empty()) {
        failure_condition(status, prior, failed, why);
        trigger_.wake_at(now_ms + 1000);
    } else if (deferred) {
        failure_condition(status, prior, "PodBackoff", "Waiting before replacing a terminated Pod");
    }
    if (prior && models::json_equal(*prior, status)) return;
    if (!failed.empty()) event(failed, why, true);
    set.set("status", std::move(status));
    if (!store_.put_extended(key, set.to_string(), true, true, version).ok()) trigger_.wake_at(now_ms + 1000);
}

} // namespace kube32::controller
